local M = {
    state = {
        updated_at = -1,
        cvars = {},
        teams = {
            aliens = {},
            humans = {},
        },
    },
}

local REFRESH_INTERVAL = 3000

local OBSERVED_CVARS = {
    "lua_pve_max_builders",
    "g_bot_buildAliens",
    "g_bot_buildHumans",
    "g_bot_buildNumEggs",
    "g_bot_buildNumTelenodes",
    "g_bot_builder",
    "g_bot_builderupg",
    "g_bot_ckit",
    "g_bot_extinguishFire",
    "g_bot_chasetime",
    "g_bot_aliensenseRange",
    "g_bot_humansenseRange",
    "g_bot_defaultBehaviorAlien",
    "g_bot_defaultBehaviorHuman",
    "g_maxMiners",
    "g_timelimit",
}

local function entity_ref(ent)
    if not ent then
        return nil
    end

    return {
        number = ent.number,
        generation = ent.generation,
    }
end

local function resolve_entity(ref)
    if not ref then
        return nil
    end

    local ent = sgame.entity[ref.number]
    if not ent or ent.generation ~= ref.generation then
        return nil
    end

    return ent
end

local function new_team_snapshot(name)
    return {
        name = name,
        entities = {},
        weapons = {},
        classes = {},
        buildables = {},
    }
end

local function normalize_team_name(team)
    if team == "alien" or team == "aliens" then
        return "aliens"
    end

    if team == "human" or team == "humans" then
        return "humans"
    end

    return nil
end

local function team_level(team_name)
    if team_name == "aliens" then
        return sgame.level.aliens
    end

    if team_name == "humans" then
        return sgame.level.humans
    end

    return nil
end

local function increment(map, key)
    if not key then
        return
    end

    map[key] = (map[key] or 0) + 1
end

local function buildable_attr(name)
    return Unv.buildables[name]
end

local function buildable_cost(name)
    local buildable = name and buildable_attr(name) or nil
    return buildable and buildable.build_points or 32767
end

local function buildable_unlocked(team_name, name)
    local buildable = name and buildable_attr(name) or nil
    local team = team_level(team_name)
    if not buildable or not team then
        return false
    end

    return team.overload_progress >= buildable.unlock_threshold
end

function M.buildable_cost(name)
    return buildable_cost(name)
end

function M.buildable_unlocked(team, name)
    return buildable_unlocked(normalize_team_name(team), name)
end

local function count_weapon(team_name, weapon_name, exclude_entity_num)
    local team = M.state.teams[team_name]
    if not team then
        return 0
    end

    local count = (team.weapons and team.weapons[weapon_name]) or 0
    local excluded = team.entities and team.entities[exclude_entity_num]
    if excluded and excluded.weapon == weapon_name then
        count = count - 1
    end
    return count
end

local snapshot_time
local bot_rosters

local function refresh_snapshot()
    local level = sgame.level
    if snapshot_time == level.time then
        return
    end

    local snapshots = { aliens = new_team_snapshot("aliens"), humans = new_team_snapshot("humans") }
    local rosters = { aliens = {}, humans = {} }
    local entities = sgame.entity

    for number = 0, level.max_clients - 1 do
        local ent = entities[number]
        local client = ent and ent.client
        local team_name = client and normalize_team_name(ent.team)
        if team_name then
            local team = snapshots[team_name]
            local info = {
                ref = entity_ref(ent),
                weapon = client.weapon,
                class = client.class,
                is_bot = ent.bot ~= nil,
            }
            team.entities[number] = info
            increment(team.weapons, info.weapon)
            increment(team.classes, info.class)
            if info.is_bot then
                local roster = rosters[team_name]
                roster[#roster + 1] = number
            end
        end
    end

    local buildables = entities.buildable_counts()
    snapshots.aliens.buildables = buildables.aliens
    snapshots.humans.buildables = buildables.humans
    bot_rosters = rosters
    M.state.teams = snapshots
    snapshot_time = level.time
end

local function count_buildable(team_name, name)
    local team = M.state.teams[team_name]
    if not team then
        return 0
    end

    return team.buildables[name] or 0
end

local function refresh_cvars()
    local cvars = {}
    for _, name in ipairs(OBSERVED_CVARS) do
        cvars[name] = Cvar.get(name)
    end
    M.state.cvars = cvars
end

function M.refresh()
    if M.state.updated_at < 0
        or sgame.level.time - M.state.updated_at >= REFRESH_INTERVAL then
        refresh_cvars()
        M.state.updated_at = sgame.level.time
    end

    return M.state
end

local empty_roster = {}

-- Rosters are shared for the current server frame. Callers must not mutate them.
function M.team_bot_numbers(team)
    refresh_snapshot()
    return bot_rosters[normalize_team_name(team)] or empty_roster
end

function M.team(team)
    refresh_snapshot()
    return M.state.teams[normalize_team_name(team)]
end

function M.main_buildable_name(team)
    local team_name = normalize_team_name(team)
    if team_name == "humans" then
        return "reactor"
    elseif team_name == "aliens" then
        return "overmind"
    end
end

function M.has_usable_building(team, mind, name)
    local target = name and mind and mind:closestBuilding(name)
    local entity = target and target.entity
    local buildable = entity and entity.buildable
    -- Bot perception ignores unfinished friendly structures. Recheck power
    -- and health in case it still references a structure lost this tick.
    return buildable ~= nil and buildable.name == name
        and normalize_team_name(buildable.team) == normalize_team_name(team)
        and buildable.powered and buildable.health > 0
end

function M.main_buildable_up(team, mind)
    return M.has_usable_building(team, mind, M.main_buildable_name(team))
end

function M.has_teammate_weapon(team, weapon_name, exclude_entity_num)
    refresh_snapshot()
    return count_weapon(normalize_team_name(team), weapon_name, exclude_entity_num) > 0
end

function M.free_budget(team)
    local team_name = normalize_team_name(team)
    local level = team_name and team_level(team_name) or nil
    if not level then
        return 0
    end

    local free_budget = level.total_budget - level.spent_budget
    if free_budget < 0 then
        free_budget = 0
    end

    return free_budget
end

function M.usable_build_points(team)
    local team_name = normalize_team_name(team)
    local build_points = M.free_budget(team_name)

    if team_name == "aliens" and not buildable_unlocked("aliens", "booster") then
        build_points = build_points - buildable_cost("booster")
    end

    if build_points < 0 then
        return 0
    end

    return build_points
end

function M.cvar(name)
    return M.state.cvars[name] or ""
end

function M.cvar_number(name)
    return tonumber(M.cvar(name)) or 0
end

function M.default_behavior(team)
    local team_name = normalize_team_name(team)
    if not team_name then
        return "default"
    end

    local cvar = team_name == "humans"
        and "g_bot_defaultBehaviorHuman"
        or "g_bot_defaultBehaviorAlien"
    local behavior = M.cvar(cvar)
    if behavior == "" or not behavior:match("^[%w_-]+$") then
        return "default"
    end

    return behavior
end

function M.chosen_buildable(team)
    refresh_snapshot()
    local team_name = normalize_team_name(team)
    if team_name == "humans" then
        if count_buildable("humans", "reactor") == 0 then
            return "reactor"
        end
        if M.cvar_number("g_maxMiners") ~= 0 and count_buildable("humans", "drill") == 0 then
            return "drill"
        end
        if count_buildable("humans", "telenode") < M.cvar_number("g_bot_buildNumTelenodes") then
            return "telenode"
        end
        if count_buildable("humans", "arm") == 0 then
            return "arm"
        end
        if count_buildable("humans", "medistat") == 0 then
            return "medistat"
        end
        return "mgturret"
    end

    if team_name == "aliens" then
        if count_buildable("aliens", "overmind") == 0 then
            return "overmind"
        end
        if M.cvar_number("g_maxMiners") ~= 0 and count_buildable("aliens", "leech") == 0 then
            return "leech"
        end
        if count_buildable("aliens", "eggpod") < math.floor(M.cvar_number("g_bot_buildNumEggs") / 2) then
            return "eggpod"
        end
        if buildable_unlocked("aliens", "booster") and count_buildable("aliens", "booster") == 0 then
            return "booster"
        end
        if count_buildable("aliens", "eggpod") < M.cvar_number("g_bot_buildNumEggs") then
            return "eggpod"
        end
        return "acid_tube"
    end

    return nil
end

function M.chosen_buildable_cost(team)
    return buildable_cost(M.chosen_buildable(team))
end

function M.entity_ref(ent)
    return entity_ref(ent)
end

function M.resolve_entity(ref)
    return resolve_entity(ref)
end

return M
