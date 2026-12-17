local constants = require("bots/consts.lua")
local STATUS_FAILURE = constants.STATUS_FAILURE
local STATUS_SUCCESS = constants.STATUS_SUCCESS
local STATUS_RUNNING = constants.STATUS_RUNNING
local PMF_QUEUED = constants.PMF_QUEUED
package.loaded["bots/common.lua"] = nil

local cache = require("bots/cache.lua")
local common = require("bots/common.lua")
local behavior_state = require("bots/state.lua")
local task_runtime = require("bots/task.lua")
local boss = require("bots/boss.lua")
local weapons = Unv.weapons
local random = math.random
local elapsed_since = common.elapsed_since
local is_alien = common.is_alien
local is_human = common.is_human
local should_spawn = common.should_spawn
local target_entity = common.target_entity
local health_fraction = common.health_fraction
local building_distance = common.building_distance
local recently_attacked = common.recently_attacked
local use_medkit_if_low = common.use_medkit_if_low
local try_evolve_targets = common.try_evolve_targets
local human_repair_target_info = common.human_repair_target_info
local roam_buildings = common.roam_buildings
local STATE = behavior_state.new_behavior("pve", {
    alien_target_lock = {},
    alien_combat_until = {},
    builder_assignment = {},
    builder_risk = {},
    roles = {},
    build_failures = {},
    build_retry_after = {},
    build_reposition_until = {},
    equip_retry_at = {},
    builder_overload_retry_at = {},
    team_buildable_counts = {},
    team_buildable_loss_until = {},
    spawn_evolve_attempt_time = {},
    tasks = {},
    boss_epoch = {},
    recovery = {},
}, {
    "alien_target_lock", "alien_combat_until", "builder_assignment", "roles", "build_failures",
    "build_retry_after", "build_reposition_until",
    "equip_retry_at",
    "builder_overload_retry_at",
    "team_buildable_counts", "team_buildable_loss_until",
    "spawn_evolve_attempt_time", "tasks", "builder_risk",
})
local SUPPLY = require("bots/resupply.lua").new(STATE.equip_retry_at)

local TASKS = task_runtime.new_runtime(STATE.tasks)

local PVE_MAX_BUILDERS = 3
local PVE_RECOVERY_RESPAWN_MS = 5000
local PVE_BUILD_OPENING_DELAY = {
    home_builder = { 0, 2000 },
    forward_builder = { 10000, 15000 },
    roaming_builder = { 5000, 9000 },
}
local PVE_BUILD_FAILURE_BASE_DELAY_MS = 750
local PVE_BUILD_FAILURE_MAX_DELAY_MS = 5000
local PVE_BUILD_REPOSITION_THRESHOLD = 3
local PVE_BUILD_REPOSITION_MS = 2000
local PVE_HUMAN_BUILDER_SEARCH_MS = 4000
local PVE_FORWARD_RADIUS_START = 300
local PVE_FORWARD_DEATH_BUFFER = 300
local PVE_FORWARD_BAND_WIDTH = 400
local PVE_FORWARD_NARROW_STEP = 200
local PVE_BUILDER_DANGER_MS = 8000
local PVE_BUILDER_DEATH_AVOID_MS = 30000
local PVE_BUILDER_DANGER_RADIUS = 350
local PVE_FORWARD_ENEMY_RANGE = 600
local PVE_RADIUS_MIN = 500
local PVE_RADIUS_MAX = 2500
local PVE_RADIUS_RAMP_MS = 15 * 60 * 1000
local PVE_STRUCTURE_LOSS_HOLD_MS = 60000
local PVE_HUMAN_PRESSURE_RADIUS = 500
local ALIEN_TARGETS = common.ALIEN_TARGETS

local function enemy_seen_since_spawn(mind)
    return mind.enemyLastSeen and mind.spawnTime and mind.enemyLastSeen >= mind.spawnTime
end

local function random_choice(options)
    if not options or #options == 0 then
        return nil
    end

    return options[random(#options)]
end

local function opening_build_delay_active(number, now, spawn_time)
    local window = PVE_BUILD_OPENING_DELAY[STATE.roles[number]]
    if not window or not spawn_time then
        return false
    end

    local seed = number * 1103 + spawn_time
    local delay = window[1] + seed % (window[2] - window[1] + 1)
    return now < spawn_time + delay
end

local function entity_is_alive(entity)
    if not entity then
        return false
    end

    local client = entity.client
    if client then
        return client.health and client.health > 0 or false
    end

    local buildable = entity.buildable
    if buildable then
        return buildable.health and buildable.health > 0 or false
    end

    return true
end

local function clear_alien_target_lock(number)
    STATE.alien_target_lock[number] = nil
end

local function clear_alien_combat_latch(number)
    STATE.alien_combat_until[number] = nil
end

local function clear_build_failure_state(number)
    STATE.build_failures[number] = nil
    STATE.build_retry_after[number] = nil
    STATE.build_reposition_until[number] = nil
end

local function clear_builder_assignment(number)
    STATE.builder_assignment[number] = nil
    if STATE.roles[number] == "home_builder" or STATE.roles[number] == "forward_builder" or STATE.roles[number] == "roaming_builder" then
        STATE.roles[number] = nil
    end
end

local function builder_assignment_team(number)
    return STATE.builder_assignment[number]
end

local function has_builder_assignment(number, team_name)
    local assigned_team = builder_assignment_team(number)
    if not assigned_team then
        return false
    end

    if team_name ~= nil then
        return assigned_team == team_name
    end

    return true
end

local function assign_builder(number, team_name)
    STATE.builder_assignment[number] = team_name
end

local function clear_team_state(team)
    for number, assigned_team in pairs(STATE.builder_assignment) do
        if common.is_human(assigned_team) == common.is_human(team)
            and common.is_alien(assigned_team) == common.is_alien(team) then
            STATE.builder_assignment[number] = nil
        end
    end

    for _, entity in pairs(sgame.entity) do
        if (common.is_human(entity.team) and common.is_human(team))
            or (common.is_alien(entity.team) and common.is_alien(team)) then
            clear_alien_target_lock(entity.number)
            clear_alien_combat_latch(entity.number)
            TASKS.clear(entity.number)
            clear_build_failure_state(entity.number)
            STATE.roles[entity.number] = nil
            STATE.builder_risk[entity.number] = nil
        end
    end
end

local function build_retry_active(number, now)
    local retry_at = STATE.build_retry_after[number]
    return retry_at ~= nil and now ~= nil and retry_at > now or false
end

local function build_reposition_active(number, now)
    local reposition_until = STATE.build_reposition_until[number]
    return reposition_until ~= nil and now ~= nil and reposition_until > now or false
end

local function note_build_failure(number, now)
    local failures = (STATE.build_failures[number] or 0) + 1
    STATE.build_failures[number] = failures

    local delay = PVE_BUILD_FAILURE_BASE_DELAY_MS * failures
    if delay > PVE_BUILD_FAILURE_MAX_DELAY_MS then
        delay = PVE_BUILD_FAILURE_MAX_DELAY_MS
    end

    STATE.build_retry_after[number] = now + delay
    if failures >= PVE_BUILD_REPOSITION_THRESHOLD then
        STATE.build_reposition_until[number] = now + PVE_BUILD_REPOSITION_MS
    end
end

local function lock_alien_target(number, entity, now)
    if not entity or not entity_is_alive(entity) then
        return
    end

    STATE.alien_target_lock[number] = {
        ref = cache.entity_ref(entity),
        seen_at = now,
    }
end

local function alien_combat_latched(number, now)
    local until_time = STATE.alien_combat_until[number]
    return until_time and until_time > now or false
end

local function note_alien_combat(number, now, duration)
    STATE.alien_combat_until[number] = now + duration
end

local function alien_target_lock(number)
    return STATE.alien_target_lock[number]
end

local function is_hostile_target(team, target)
    if not target or target.kind ~= "entity" then
        return false
    end

    if not entity_is_alive(target.entity) then
        return false
    end

    local target_team = target.team
    if not target_team then
        return false
    end

    if is_human(team) then
        return is_alien(target_team)
    end

    if is_alien(team) then
        return is_human(target_team)
    end

    return false
end

local function distance_to_target(ctx, target)
    local entity = target_entity(target)
    if entity then
        return ctx:distanceToEntity(entity)
    end

    if target and target.kind == "coordinates"
        and target.positionX ~= nil
        and target.positionY ~= nil
        and target.positionZ ~= nil then
        return ctx:distanceToPosition(target.positionX, target.positionY, target.positionZ)
    end

    if target and target.kind == "coordinates" then
        return ctx:distanceToPosition(target.position)
    end

    return nil
end

local function is_builder(team, client)
    if is_alien(team) then
        return client.class == "builder" or client.class == "builderupg"
    end

    if is_human(team) then
        return client.weapon == "ckit"
    end

    return false
end

local function team_level(team)
    if is_alien(team) then
        return sgame.level.aliens
    end

    if is_human(team) then
        return sgame.level.humans
    end

    return nil
end

local function choose_alien_enemy(number, now, sensed_entity, enemy_visible, hostile_goal, goal, ctx)
    local lock = alien_target_lock(number)
    local locked_entity = lock and cache.resolve_entity(lock.ref) or nil
    local aliensense_range = cache.cvar_number("g_bot_aliensenseRange")
    local chase_time = cache.cvar_number("g_bot_chasetime")

    if sensed_entity and not entity_is_alive(sensed_entity) then
        sensed_entity = nil
    end

    if locked_entity and not entity_is_alive(locked_entity) then
        clear_alien_target_lock(number)
        lock = nil
        locked_entity = nil
    end

    if sensed_entity and enemy_visible then
        lock_alien_target(number, sensed_entity, now)
        return sensed_entity
    end

    if hostile_goal then
        local goal_entity = target_entity(goal)
        if goal_entity and entity_is_alive(goal_entity) then
            lock_alien_target(number, goal_entity, now)
            return goal_entity
        end
    end

    if not locked_entity then
        if sensed_entity then
            lock_alien_target(number, sensed_entity, now)
            note_alien_combat(number, now, 1500)
            return sensed_entity
        end

        clear_alien_target_lock(number)
        clear_alien_combat_latch(number)
        return nil
    end

    local locked_distance = ctx:distanceToEntity(locked_entity)
    if locked_distance and aliensense_range > 0 and locked_distance <= aliensense_range then
        lock.seen_at = now
        note_alien_combat(number, now, 1500)
        return locked_entity
    end

    if elapsed_since(now, lock.seen_at) <= chase_time then
        note_alien_combat(number, now, 1000)
        return locked_entity
    end

    if sensed_entity then
        lock_alien_target(number, sensed_entity, now)
        note_alien_combat(number, now, 1500)
        return sensed_entity
    end

    clear_alien_target_lock(number)
    clear_alien_combat_latch(number)
    return nil
end

local function builder_count(team, number)
    local count = 0
    for other, assigned_team in pairs(STATE.builder_assignment) do
        if other ~= number and assigned_team == team then
            local bot = sgame.entity[other]
            if bot and bot.bot and bot.team == team
                and (common.alive(bot) or should_spawn(bot, PMF_QUEUED)) then
                count = count + 1
            else
                clear_builder_assignment(other)
            end
        end
    end
    return count
end

local function choose_pve_buildable(team_name, team_snapshot)
    if not team_snapshot then
        return nil
    end

    if is_human(team_name) then
        local telenodes = team_snapshot.buildables.telenode or 0
        local arms = team_snapshot.buildables.arm or 0
        local medis = team_snapshot.buildables.medistat or 0
        local support_options = {}
        local defense_weight = 12
        local spawn_weight = 9
        local support_weight = 2

        if cache.cvar_number("g_maxMiners") ~= 0 and (team_snapshot.buildables.drill or 0) == 0 then
            return "drill"
        end

        if arms == 0 then
            support_options[#support_options + 1] = "arm"
            support_weight = support_weight + 2
        end

        if medis == 0 then
            support_options[#support_options + 1] = "medistat"
            support_weight = support_weight + 2
        end

        if #support_options == 0 then
            support_options = { "arm", "medistat" }
        end

        if telenodes == 0 then
            spawn_weight = spawn_weight + 5
        elseif telenodes == 1 then
            spawn_weight = spawn_weight + 3
        end

        local total_weight = defense_weight + spawn_weight + support_weight
        local roll = random(total_weight)

        if roll <= defense_weight then
            if cache.buildable_unlocked("humans", "rocketpod")
                and random() < cache.cvar_number("g_bot_buildProbRocketPod") then
                return "rocketpod"
            end

            return "mgturret"
        end

        roll = roll - defense_weight
        if roll <= spawn_weight then
            return "telenode"
        end

        return random_choice(support_options)
    end

    if is_alien(team_name) then
        if cache.cvar_number("g_maxMiners") ~= 0 and (team_snapshot.buildables.leech or 0) == 0 then
            return "leech"
        end

        if (team_snapshot.buildables.eggpod or 0) == 0 then
            return "eggpod"
        end

        if cache.buildable_unlocked("aliens", "booster") and (team_snapshot.buildables.booster or 0) == 0 then
            return "booster"
        end

        return random_choice({
            "eggpod",
            "acid_tube",
            "hive",
            "booster",
            "spiker",
        })
    end

    return nil
end

local function update_home_radius(team_key, team_snapshot, now)
    local counts = team_snapshot and team_snapshot.buildables or {}
    local total = 0
    for _, count in pairs(counts) do total = total + count end
    local previous = STATE.team_buildable_counts[team_key]
    if previous and total < previous then
        STATE.team_buildable_loss_until[team_key] = now + PVE_STRUCTURE_LOSS_HOLD_MS
    end
    STATE.team_buildable_counts[team_key] = total
    if (STATE.team_buildable_loss_until[team_key] or 0) > now then
        return PVE_RADIUS_MIN
    end
    return PVE_RADIUS_MIN + (PVE_RADIUS_MAX - PVE_RADIUS_MIN)
        * math.max(0, math.min(1, now / PVE_RADIUS_RAMP_MS))
end

local function setting_enabled(name)
    local value = cache.cvar(name)
    return value ~= "0" and value ~= "off" and value ~= "false"
        and value ~= "no" and value ~= "disable"
end

local function building_enabled(team)
    return setting_enabled(is_human(team) and "g_bot_buildHumans" or "g_bot_buildAliens")
end

local function can_become_builder(team)
    if is_alien(team) then
        return setting_enabled("g_bot_builderupg") or setting_enabled("g_bot_builder")
    end

    return setting_enabled("g_bot_ckit")
end

local function wants_builder(self, selected_buildable, builder, spawning, ctx)
    local team, number = self.team, self.number
    if not selected_buildable or not building_enabled(team) then
        return false
    end

    local assigned = has_builder_assignment(number, team)
    local usable_bp = cache.usable_build_points(team)
    -- Use separate entry and exit thresholds to keep assignments stable.
    if assigned then
        if usable_bp < 10 then
            return false
        end
    elseif usable_bp <= 30 or usable_bp < cache.buildable_cost(selected_buildable) then
        return false
    end

    local max_builders = tonumber(cache.cvar("lua_pve_max_builders")) or PVE_MAX_BUILDERS
    local team_bots = #cache.team_bot_numbers(team)
    if builder_count(team, number) >= math.min(max_builders, math.max(0, team_bots - 1)) then
        return false
    end

    if not spawning and not builder then
        if not can_become_builder(team) then
            return false
        end
        if is_human(team) and not cache.has_usable_building(team, self.bot.mind, "arm") then
            return false
        end
        if not assigned and is_alien(team)
            and not (ctx:canEvolveTo("builderupg") or ctx:canEvolveTo("builder")) then
            return false
        end
    end

    assign_builder(number, team)
    return true
end

local function recovery_builder(self, team_data, recovery)
    local team = self.team
    local behavior = self.bot.behavior
    local equipped, queued, alive
    for _, number in ipairs(cache.team_bot_numbers(team)) do
        local bot = sgame.entity[number]
        if bot and bot.bot and bot.bot.behavior == behavior then
            if common.alive(bot) then
                if is_builder(team, bot.client) then
                    if has_builder_assignment(number, team) then
                        return number
                    end
                    equipped = equipped or number
                end
                alive = alive or number
            elseif should_spawn(bot, PMF_QUEUED) then
                queued = queued or number
            end
        end
    end

    if equipped then
        return equipped
    end

    -- Keep the same bot nominated while it transitions from death to the spawn queue.
    if recovery.respawn and recovery.respawn_until > sgame.level.time then
        local bot = cache.resolve_entity(recovery.respawn)
        if bot and bot.team == team and bot.bot and bot.bot.behavior == behavior
            and not common.alive(bot) then
            return bot.number
        end
    end
    if queued then
        return queued
    end
    -- The engine needs a surviving spawn to turn a fighter into a recovery builder.
    if not recovery.spawn_failed and team_data and (team_data.num_spawns or 0) > 0 then
        local spawn_name = is_human(team) and "telenode" or "eggpod"
        local candidate = alive and sgame.entity[alive]
        if candidate and cache.has_usable_building(team, candidate.bot.mind, spawn_name) then
            return alive
        end
    end
end

local function choose_spawn(team, builder, ctx)
    if is_alien(team) then
        if builder then
            local status = ctx:spawnAs("builderupg")
            if status ~= STATUS_FAILURE then
                return status
            end
            return ctx:spawnAs("builder")
        end
        return ctx:spawnAs("level0")
    end

    if is_human(team) then
        return ctx:spawnAs(builder and "ckit" or "rifle")
    end

    return STATUS_FAILURE
end

local function become_builder(team, number, client, builder_elapsed, ctx)
    if is_alien(team) then
        if client.class == "builder" or client.class == "builderupg" then
            return STATUS_FAILURE
        end

        if builder_elapsed >= 20000 then
            ctx:resetMyTimer()
            return STATUS_FAILURE
        end

        local status = ctx:evolveTo("builderupg")
        if status ~= STATUS_FAILURE then
            return status
        end

        status = ctx:evolveTo("builder")
        if status ~= STATUS_FAILURE then
            return status
        end

        return STATUS_FAILURE
    end

    if is_human(team) then
        if client.weapon == "ckit" then
            return STATUS_FAILURE
        end

        if builder_elapsed >= 20000 then
            ctx:resetMyTimer()
            return STATUS_FAILURE
        end

        return ctx:buyPrimary("ckit")
    end

    return STATUS_FAILURE
end

local function maybe_build(builder, selected_buildable, level, mind, number, ctx, recovering_main)
    if not builder or not selected_buildable then
        return STATUS_FAILURE
    end

    if build_retry_active(number, level.time) then
        return STATUS_FAILURE
    end

    if not recovering_main
        and opening_build_delay_active(number, level.time, mind.spawnTime) then
        return STATUS_FAILURE
    end

    if not ctx:canBuild(selected_buildable) then
        note_build_failure(number, level.time)
        return STATUS_FAILURE
    end

    local status = ctx:buildNow(selected_buildable)
    if status ~= STATUS_FAILURE then
        clear_build_failure_state(number)
    else
        note_build_failure(number, level.time)
    end

    return status
end

local function human_repair_target(mind)
    local info = human_repair_target_info(mind)
    return info and info.target or nil
end

local function roam_enemy_base(team, ctx)
    if is_human(team) then
        local status = roam_buildings(ctx, { "overmind", "eggpod" }, PVE_HUMAN_PRESSURE_RADIUS)
        return status ~= STATUS_FAILURE and status or ctx:roam()
    end

    if is_alien(team) then
        local status = roam_buildings(ctx, { "reactor", "telenode" }, PVE_HUMAN_PRESSURE_RADIUS)
        return status ~= STATUS_FAILURE and status or ctx:roam()
    end

    return STATUS_FAILURE
end

local function maybe_retire_builder(team, number, client, builder, wants_build, level, ctx, mind)
    if not builder or wants_build or not cache.main_buildable_up(team, mind) then
        return STATUS_FAILURE
    end

    if is_human(team) then
        if human_repair_target(mind) then
            return ctx:repair()
        end
        if cache.usable_build_points(team) >= 10 then
            local status = common.equip_and_buy_overload(client, ctx, STATE.equip_retry_at, number, level.time)
            if status ~= STATUS_FAILURE then
                return status
            end
        end
        return ctx:buyPrimary("rifle")
    end

    if is_alien(team) then
        for _, group in ipairs(ALIEN_TARGETS) do
            local available = {}
            for _, target in ipairs(group) do
                if ctx:canEvolveTo(target) then
                    available[#available + 1] = target
                end
            end
            if #available > 0 then
                return ctx:evolveTo(available[random(#available)])
            end
        end
    end

    return STATUS_FAILURE
end

local maybe_extinguish_fire = common.maybe_extinguish_fire

local function maybe_evolve(self, team, client, builder, health_frac, ctx, level, mind, enemy_visible,
    post_spawn_attempt)
    if not is_alien(team) or not cache.main_buildable_up(team, mind) then
        return STATUS_FAILURE
    end

    if builder then
        return STATUS_FAILURE
    end

    if enemy_visible and not post_spawn_attempt then
        return STATUS_FAILURE
    end

    local spawn_elapsed = elapsed_since(level.time, mind.spawnTime)
    if spawn_elapsed <= 1500 and not post_spawn_attempt then
        return STATUS_FAILURE
    end

    if health_frac < 0.6 then
        return STATUS_FAILURE
    end

    local status = try_evolve_targets(self, ctx, client, level, ALIEN_TARGETS)
    return status, true
end

local function maybe_fight(state, ctx)
    local enemy = state.enemy
    local hostile_goal = state.hostile_goal
    local team = state.team
    local enemy_target = state.enemy_target

    if not enemy and not hostile_goal then
        return STATUS_FAILURE
    end

    if state.enemy_visible then
        return ctx:fight()
    end

    if is_alien(team) and hostile_goal then
        return ctx:fight()
    end

    if is_human(team) and (enemy or hostile_goal) then
        return ctx:fight()
    end

    if enemy and enemy_target.distance and enemy_target.distance < 500 and ctx:directPathToEntity(enemy) then
        return ctx:fight()
    end

    return STATUS_FAILURE
end

local function maybe_heal_or_fight_alien(state, ctx, patrol)
    local mind = state.mind
    local now = state.level.time
    local overmind_distance = building_distance(mind, "overmind")
    local booster_distance = building_distance(mind, "booster")
    local recently_in_combat = enemy_seen_since_spawn(mind)
        and elapsed_since(now, mind.enemyLastSeen) < 2000
    local under_attack = recently_attacked(state.level, mind, 2000)
    local latched = alien_combat_latched(state.number, now)
    local has_target = not patrol and (state.enemy ~= nil or state.hostile_goal)
    local stuck_for = elapsed_since(now, mind.stuckTime)

    if stuck_for > 45000 then
        ctx:say("I've been stuck for too long and can't get free.")
        return ctx:suicide()
    end

    if has_target or recently_in_combat or latched then
        if patrol then
            return STATUS_FAILURE
        end
        local status = maybe_fight(state, ctx)
        if status ~= STATUS_FAILURE then
            note_alien_combat(state.number, now, 1500)
        end
        return status
    end

    if state.health_frac < 0.4 and not under_attack then
        local status = ctx:heal()
        if status ~= STATUS_FAILURE then
            return status
        end

        if overmind_distance == nil or overmind_distance > 200 then
            status = ctx:roamInRadius("overmind", 200)
            if status ~= STATUS_FAILURE then
                return status
            end
        end

        if booster_distance == nil or booster_distance > 200 then
            status = ctx:roamInRadius("booster", 200)
            if status ~= STATUS_FAILURE then
                return status
            end
        end

        return STATUS_FAILURE
    end

    return STATUS_FAILURE
end

local function maybe_repair(team, number, weapon, team_snapshot, ctx, mind)
    if not is_human(team) or not team_snapshot then
        return STATUS_FAILURE
    end

    local target = human_repair_target(mind)
    if not target then
        return STATUS_FAILURE
    end

    if cache.has_teammate_weapon(team, "ckit", number) and weapon ~= "ckit" then
        return STATUS_FAILURE
    end

    if not has_builder_assignment(number) and builder_count(team, number) > 0 then
        return STATUS_FAILURE
    end

    if weapon ~= "ckit" then
        return ctx:buyPrimary("ckit")
    end

    return ctx:repair()
end

local function maybe_reload(team, client, weapon_attr, level, ctx, mind, enemy_visible)
    if not is_human(team)
        or enemy_visible
        or elapsed_since(level.time, mind.enemyLastSeen) <= 3000
        or not weapon_attr
        or weapon_attr.ammo <= 0
        or (client.ammo / weapon_attr.ammo) >= 0.4 then
        return STATUS_FAILURE
    end

    return ctx:reload()
end

local function maybe_rush(builder, base_rush_score, ctx)
    if builder or base_rush_score <= 0.5 then
        return STATUS_FAILURE
    end

    return ctx:rush()
end

local function timed_rush_score(level)
    local timelimit_minutes = cache.cvar_number("g_timelimit")
    if timelimit_minutes <= 0 or not level or not level.time then
        return 0
    end

    local timelimit_ms = timelimit_minutes * 60 * 1000
    if timelimit_ms <= 0 then
        return 0
    end

    local progress = level.time / timelimit_ms
    if progress <= 0.5 then
        return 0
    end

    local rush_score = (progress - 0.5) * 2
    if rush_score > 1 then
        return 1
    end

    return rush_score
end

local function combat_active(state)
    if state.enemy or state.hostile_goal then
        return true
    end

    if is_alien(state.team) then
        local recently_in_combat = enemy_seen_since_spawn(state.mind)
            and elapsed_since(state.level.time, state.mind.enemyLastSeen) < 2000
        return recently_in_combat or alien_combat_latched(state.number, state.level.time)
    end

    return false
end

local function search_as_human_builder(state, ctx)
    local status = maybe_reload(state.team, state.client, state.weapon_attr, state.level, ctx, state.mind, state.enemy_visible)
    if status ~= STATUS_FAILURE then
        return status
    end

    if state.enemy_visible then
        status = ctx:flee()
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    return ctx:roam()
end

local function run_builder_task(task, state, ctx)
    if not state.wants_build then
        return STATUS_FAILURE
    end

    if state.recovering_main then
        task.search_until = nil
        local status = maybe_build(state.builder, state.selected_buildable, state.level, state.mind,
            state.number, ctx, true)
        if status ~= STATUS_FAILURE then
            return status
        end
        return ctx:roam()
    end

    local forward = state.role == "forward_builder"
    local now = state.level.time
    local mobile = forward or state.role == "roaming_builder"
    local human = is_human(state.team)
    local enemy_anchor = human and "overmind" or "reactor"
    local risk = STATE.builder_risk[state.number]
    local contested = mobile and state.enemy_visible and state.enemy and state.enemy.client
        and (ctx:distanceToEntity(state.enemy) or math.huge) <= PVE_FORWARD_ENEMY_RANGE
    if contested then
        risk.danger_origin = state.enemy.origin
        risk.danger_until = now + PVE_BUILDER_DANGER_MS
    end
    local function near_danger(origin, until_time)
        return origin and now < until_time
            and ctx:distanceToPosition(origin) < PVE_BUILDER_DANGER_RADIUS
    end
    local unsafe = mobile and (contested or near_danger(risk.danger_origin, risk.danger_until)
        or near_danger(risk.death_origin, risk.death_until))

    local has_builder_equipment = state.builder
    if not has_builder_equipment
        and not (human and task.search_until)
        and not can_become_builder(state.team) then
        return STATUS_FAILURE
    end

    if human and cache.main_buildable_up(state.team, state.mind)
        and has_builder_equipment and (state.client.credits or 0) > 0 then
        local retry_at = STATE.builder_overload_retry_at[state.number]
        if not retry_at or retry_at <= state.level.time then
            local status = common.buy_overload_upgrades(state.client, ctx)
            if status ~= STATUS_FAILURE then
                STATE.builder_overload_retry_at[state.number] = state.level.time + 5000
                return status
            end
        end
    end

    if task.search_until and human then
        if state.level.time < task.search_until and not human_repair_target(state.mind) then
            return search_as_human_builder(state, ctx)
        end
        task.search_until = nil
    end

    local status = become_builder(state.team, state.number, state.client, state.builder_elapsed, ctx)
    if status ~= STATUS_FAILURE then
        clear_build_failure_state(state.number)
        task.search_until = nil
        return STATUS_RUNNING
    end

    if human and not has_builder_equipment then
        status = ctx:roam()
        if status ~= STATUS_FAILURE then
            return status
        end

        return STATUS_RUNNING
    end

    task.search_until = nil

    local function builder_anchor()
        if state.role == "roaming_builder" then return ctx:roam() end
        if state.role == "forward_builder" then
            local inner = risk.forward_min or 0
            local outer = inner > 0 and inner + PVE_FORWARD_BAND_WIDTH or PVE_FORWARD_RADIUS_START
            return ctx:roamInRadius(enemy_anchor, outer, inner)
        end
        local anchor = human and "reactor" or "overmind"
        return ctx:roamInRadius(anchor, state.home_radius)
    end

    if opening_build_delay_active(state.number, now, state.mind.spawnTime) then
        return builder_anchor()
    end

    if not forward and build_reposition_active(state.number, now) then
        status = builder_anchor()
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    if has_builder_equipment and not unsafe then
        status = maybe_build(has_builder_equipment, state.selected_buildable, state.level, state.mind, state.number, ctx)
        if status ~= STATUS_FAILURE then
            if forward and status == STATUS_SUCCESS and risk.forward_min then
                local distance = building_distance(state.mind, enemy_anchor)
                if distance and distance >= risk.forward_min
                    and distance <= risk.forward_min + PVE_FORWARD_BAND_WIDTH then
                    local inner = risk.forward_min - PVE_FORWARD_NARROW_STEP
                    risk.forward_min = inner > 0 and inner or nil
                end
            end
            return status
        end

        if human and not mobile
            and state.client.weapon == "ckit"
            and not human_repair_target(state.mind)
            and not ctx:canBuild(state.selected_buildable) then
            task.search_until = state.level.time + PVE_HUMAN_BUILDER_SEARCH_MS

            status = ctx:roam()
            if status ~= STATUS_FAILURE then
                return status
            end

            return STATUS_RUNNING
        end
    end

    if human and has_builder_equipment and state.client.weapon == "ckit" and state.enemy_visible then
        status = ctx:flee()
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    if is_alien(state.team) and state.health_frac < 0.2 then
        status = ctx:heal()
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    return builder_anchor()
end

local function should_preempt_builder_task(task, state, ctx)
    return not state.wants_build
end

local function new_builder_task()
    return {
        preempt_cooldown_ms = 750,
        run = run_builder_task,
        should_preempt = should_preempt_builder_task,
    }
end

local function run_attack_task(task, state, ctx)
    if is_alien(state.team) then
        local status = maybe_extinguish_fire(state.team, state.client, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end

        return maybe_heal_or_fight_alien(state, ctx)
    end

    local status = maybe_fight(state, ctx)
    if status ~= STATUS_FAILURE then
        return status
    end

    if state.builder and state.client.weapon == "ckit" and state.enemy_visible then
        status = ctx:flee()
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    return roam_enemy_base(state.team, ctx)
end

local function should_preempt_attack_task(task, state, ctx)
    return not combat_active(state)
end

local function new_attack_task()
    return {
        preempt_cooldown_ms = 750,
        run = run_attack_task,
        should_preempt = should_preempt_attack_task,
    }
end

local function run_roam_task(task, state, ctx)
    if is_alien(state.team) then
        local status = maybe_extinguish_fire(state.team, state.client, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end

        status = maybe_evolve(state.self, state.team, state.client, state.builder, state.health_frac,
            ctx, state.level, state.mind, state.enemy_visible)
        if status ~= STATUS_FAILURE then
            return status
        end

        status = maybe_heal_or_fight_alien(state, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end

    else
        local status = maybe_fight(state, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end

        status = maybe_repair(state.team, state.number, state.weapon, state.team_snapshot, ctx, state.mind)
        if status ~= STATUS_FAILURE then
            return status
        end

        status = maybe_reload(state.team, state.client, state.weapon_attr, state.level, ctx, state.mind, state.enemy_visible)
        if status ~= STATUS_FAILURE then
            return status
        end

        status = SUPPLY.resupply(state, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end

    end

    if state.builder and state.wants_build then
        local status = maybe_build(state.builder, state.selected_buildable, state.level, state.mind, state.number, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    local status = maybe_rush(state.builder, state.base_rush_score, ctx)
    if status ~= STATUS_FAILURE then
        return status
    end

    return ctx:roam()
end

local function should_preempt_roam_task(task, state, ctx)
    return state.wants_build or combat_active(state)
end

local function new_roam_task()
    return {
        preempt_cooldown_ms = 1500,
        run = run_roam_task,
        should_preempt = should_preempt_roam_task,
    }
end

local function friendly_base_patrol(state, ctx)
    if is_human(state.team) then
        local status = roam_buildings(ctx, { "reactor", "telenode", "arm", "medistat" }, 500)
        return status ~= STATUS_FAILURE and status or ctx:roam()
    end

    local status = roam_buildings(ctx, { "overmind", "eggpod", "booster" }, 500)
    return status ~= STATUS_FAILURE and status or ctx:roam()
end

local function new_defender_task()
    return {
        preempt_cooldown_ms = 750,
        run = function(task, state, ctx)
            if combat_active(state) then
                local status = run_attack_task(task, state, ctx)
                if status ~= STATUS_FAILURE then return status end
            end
            if is_alien(state.team) then
                local status = maybe_heal_or_fight_alien(state, ctx, true)
                if status ~= STATUS_FAILURE then return status end
            end
            return friendly_base_patrol(state, ctx)
        end,
        should_preempt = function(task, state) return state.wants_build end,
    }
end

local function assign_role(state)
    local number = state.number
    local role = STATE.roles[number]
    if state.wants_build then
        if role ~= "home_builder" and role ~= "forward_builder" and role ~= "roaming_builder" then
            local other_builders = 0
            for other, assigned_team in pairs(STATE.builder_assignment) do
                if other ~= number and assigned_team == state.team then other_builders = other_builders + 1 end
            end
            role = other_builders == 0 and "home_builder" or (other_builders == 1 and "forward_builder" or "roaming_builder")
        end
        STATE.roles[number] = role
        return role
    end

    if role == "home_builder" or role == "forward_builder" or role == "roaming_builder" then
        role = nil
        STATE.roles[number] = nil
    end
    local bots = cache.team_bot_numbers(state.team)
    local has_defender = false
    for _, bot_number in ipairs(bots) do
        if STATE.roles[bot_number] == "defender" then has_defender = true end
    end
    if not has_defender and bots[1] then
        for _, bot_number in ipairs(bots) do
            local assigned = STATE.roles[bot_number]
            if assigned ~= "home_builder" and assigned ~= "forward_builder" and assigned ~= "roaming_builder" then
                STATE.roles[bot_number] = "defender"
                has_defender = true
                break
            end
        end
    end

    role = STATE.roles[number]
    if role then return role end
    local unassigned = 0
    local roamer = false
    for _, bot_number in ipairs(bots) do
        if not STATE.roles[bot_number] then unassigned = unassigned + 1 end
        if STATE.roles[bot_number] == "roamer" then roamer = true end
    end
    role = (not roamer and unassigned >= 2) and "roamer" or "attacker"
    STATE.roles[number] = role
    return role
end

local function select_task(state)
    if state.wants_build then
        return new_builder_task()
    end

    local role = state.role
    if role == "defender" then
        return new_defender_task()
    end
    if role == "attacker" or combat_active(state) then
        return new_attack_task()
    end

    return new_roam_task()
end

return function(self, ctx)
    local client = self.client
    local team = self.team
    local number = self.number
    local level = sgame.level
    local team_level_data = team_level(team)
    cache.refresh()
    local team_key = common.is_human(team) and "humans" or "aliens"
    local boss_epoch = boss.epoch(team)
    if STATE.boss_epoch[team_key] ~= boss_epoch then
        clear_team_state(team)
        STATE.recovery[team_key] = nil
        STATE.boss_epoch[team_key] = boss_epoch
    end
    local team_snapshot = cache.team(team)
    local home_radius = update_home_radius(team_key, team_snapshot, level.time)
    local main = cache.main_buildable_name(team)
    local main_missing = main ~= nil and team_snapshot ~= nil and (team_snapshot.buildables[main] or 0) == 0
        and not cache.main_buildable_up(team, self.bot.mind)
    local boss_active = boss.active(team)
    local selected_buildable = main_missing and main or choose_pve_buildable(team, team_snapshot)
    local recovery
    local recovering_main = false
    if main_missing and not boss_active and building_enabled(team)
        and cache.free_budget(team) >= cache.buildable_cost(main) then
        recovery = STATE.recovery[team_key] or {}
        STATE.recovery[team_key] = recovery
        local candidate = recovery_builder(self, team_level_data, recovery)
        if candidate ~= recovery.builder then
            if candidate then
                TASKS.clear(candidate)
                clear_build_failure_state(candidate)
            end
            recovery.builder = candidate
        end
        recovering_main = candidate == number
    else
        STATE.recovery[team_key] = nil
    end

    local function wants_this_bot_to_build(builder, spawning)
        if boss_active then
            return false
        end
        if main_missing then
            if recovering_main then
                assign_builder(number, team)
            end
            return recovering_main
        end
        return wants_builder(self, selected_buildable, builder, spawning, ctx)
    end

    local risk = STATE.builder_risk[number]
    if risk and (risk.generation ~= self.generation or risk.team ~= team) then
        STATE.builder_risk[number] = nil
        risk = nil
    end
    if risk and risk.alive_role and not common.alive(self) then
        risk.death_origin = self.origin
        risk.death_until = level.time + PVE_BUILDER_DEATH_AVOID_MS
        if risk.alive_role == "forward_builder" then
            local distance = risk.anchor_origin and ctx:distanceToPosition(risk.anchor_origin)
            if distance then
                risk.forward_min = math.min(PVE_RADIUS_MAX - PVE_FORWARD_BAND_WIDTH,
                    math.max(risk.forward_min or 0, distance + PVE_FORWARD_DEATH_BUFFER))
            end
        end
        risk.alive_role = nil
    end

    if should_spawn(self, PMF_QUEUED) then
        SUPPLY.reset(self.number)
        clear_alien_target_lock(number)
        clear_alien_combat_latch(number)
        TASKS.clear(number)
        clear_build_failure_state(number)
        STATE.builder_overload_retry_at[number] = nil
        STATE.spawn_evolve_attempt_time[number] = nil
        local builder_spawn = wants_this_bot_to_build(false, true)
        local status = choose_spawn(team, builder_spawn, ctx)
        if builder_spawn and status == STATUS_FAILURE then
            if recovering_main then
                recovery.spawn_failed = true
            end
            clear_builder_assignment(number)
            return choose_spawn(team, false, ctx)
        end
        if not builder_spawn then
            clear_builder_assignment(number)
        end
        return status
    end

    local bot = self.bot
    local mind = bot.mind

    if not client or not mind then
        print("no client or bot mind")
        return ctx:roam()
    end
    if not common.alive(self) then
        return STATUS_FAILURE
    end

    local weapon = client.weapon
    local weapon_attr = weapon and weapons[weapon] or nil
    local builder = is_builder(team, client)
    local was_assigned = has_builder_assignment(number, team)
    local wants_build = wants_this_bot_to_build(builder, false)
    if wants_build ~= was_assigned then
        TASKS.clear(number)
        clear_build_failure_state(number)
    end
    local goal = mind.goal
    local hostile_goal = is_hostile_target(team, goal)
    local enemy_target = mind.bestEnemy
    local enemy = target_entity(enemy_target)
    local enemy_visible = enemy and ctx:isVisibleEntity(enemy) or false

    if is_alien(team) then
        local selected_enemy = choose_alien_enemy(number, level.time, enemy, enemy_visible, hostile_goal, goal, ctx)
        if not selected_enemy then
            enemy_visible = false
        elseif not rawequal(selected_enemy, enemy) and (not enemy or selected_enemy.number ~= enemy.number) then
            enemy_visible = ctx:isVisibleEntity(selected_enemy)
        end
        enemy = selected_enemy
        hostile_goal = hostile_goal or enemy ~= nil
    else
        clear_alien_target_lock(number)
        clear_alien_combat_latch(number)
    end

    local health_frac = health_fraction(client)
    local builder_elapsed = elapsed_since(level.time, mind.stuckTimer)
    local base_rush_score = math.max(ctx.baseRushScore or 0, timed_rush_score(level))

    if not wants_build then
        mind.stuckTimer = level.time
        clear_build_failure_state(number)
        clear_builder_assignment(number)
    end

    if recovering_main and not builder then
        recovery.respawn = cache.entity_ref(self)
        recovery.respawn_until = level.time + PVE_RECOVERY_RESPAWN_MS
        return ctx:suicide()
    end

    if not main_missing then
        local status = maybe_retire_builder(team, number, client, builder, wants_build, level, ctx, mind)
        if status ~= STATUS_FAILURE then
            clear_build_failure_state(number)
            return status
        end
    end

    use_medkit_if_low(team, client, ctx, 50)

    local state = {
        self = self,
        client = client,
        team = team,
        number = number,
        level = level,
        team_level_data = team_level_data,
        team_snapshot = team_snapshot,
        selected_buildable = selected_buildable,
        weapon = weapon,
        weapon_attr = weapon_attr,
        builder = builder,
        wants_build = wants_build,
        recovering_main = recovering_main,
        hostile_goal = hostile_goal,
        enemy_target = enemy_target,
        enemy = enemy,
        enemy_visible = enemy_visible,
        health_frac = health_frac,
        builder_elapsed = builder_elapsed,
        base_rush_score = base_rush_score,
        home_radius = home_radius,
        mind = mind,
    }

    state.role = assign_role(state)
    if state.role == "forward_builder" or state.role == "roaming_builder" then
        risk = risk or { generation = self.generation, team = team }
        STATE.builder_risk[number] = risk
        risk.alive_role = builder and not recovering_main and state.role or nil
        local anchor = is_human(team) and "overmind" or "reactor"
        local anchor_entity = target_entity(mind:closestBuilding(anchor))
        risk.anchor_origin = anchor_entity and anchor_entity.origin or nil
    elseif risk then
        risk.alive_role = nil
    end

    local status
    if is_alien(team) and STATE.spawn_evolve_attempt_time[number] ~= mind.spawnTime then
        status = maybe_evolve(self, team, client, builder, health_frac, ctx,
            level, mind, enemy_visible, true)
        if builder or status ~= STATUS_FAILURE then
            STATE.spawn_evolve_attempt_time[number] = mind.spawnTime
        end
        if status ~= STATUS_FAILURE then
            return status
        end
    end

    local supply_status = SUPPLY.tick(state, ctx)
    if supply_status ~= STATUS_FAILURE then
        TASKS.clear(state.number)
        return supply_status
    end

    status = TASKS.tick(state, ctx, select_task)
    if status ~= STATUS_FAILURE then
        return status
    end

    return ctx:roam()
end
