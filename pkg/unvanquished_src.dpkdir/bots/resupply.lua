local constants = require("bots/consts.lua")
local cache = require("bots/cache.lua")
local common = require("bots/common.lua")
local STATUS_FAILURE = constants.STATUS_FAILURE

local LOW_HEALTH_THRESHOLD = 0.2
local RESUPPLY_OPTIONS = { health_threshold = LOW_HEALTH_THRESHOLD }

local M = {}

local function eligible(state)
    return common.is_human(state.team) and not state.wants_build and state.client.weapon ~= "ckit"
        and not common.recently_attacked(state.level, state.mind, 2000)
end

local function out_of_ammo(state)
    return state.weapon_attr and state.weapon_attr.ammo > 0 and (state.client.ammo or 0) <= 0
end

function M.new(equip_retry_at)
    local supply = {}
    local armoury_failures = {}
    local armoury_retry_at = {}

    function supply.reset(number)
        equip_retry_at[number] = nil
        armoury_failures[number] = nil
        armoury_retry_at[number] = nil
    end

    local function available_armoury(state)
        local now = state.level.time
        if (armoury_retry_at[state.number] or 0) > now
            or (equip_retry_at[state.number] or 0) > now then
            return nil
        end
        local distance = common.building_distance(state.mind, "arm")
        return distance and cache.main_buildable_up(state.team, state.mind) and distance or nil
    end

    local function attempt_armoury(state, ctx)
        local number = state.number
        local now = state.level.time
        local status = common.equip_and_buy_overload(state.client, ctx, equip_retry_at, number, now)

        if status == STATUS_FAILURE then
            local failures = math.min((armoury_failures[number] or 0) + 1, 6)
            armoury_failures[number] = failures
            armoury_retry_at[number] = now + math.min(1000 * 2 ^ (failures - 1), 30000)
        else
            armoury_failures[number] = nil
            armoury_retry_at[number] = nil
        end
        return status
    end

    function supply.resupply(state, ctx)
        if not eligible(state) then
            return STATUS_FAILURE
        end

        local target = common.human_resupply_target(
            state.level, state.mind, state.client, state.weapon_attr, RESUPPLY_OPTIONS)
        if target == "arm" and common.can_attempt_purchase(state.client) then
            if available_armoury(state) then
                return attempt_armoury(state, ctx)
            end
        elseif target == "medistat" then
            return ctx:heal()
        end
        return STATUS_FAILURE
    end

    function supply.tick(state, ctx)
        if not eligible(state) then
            return STATUS_FAILURE
        end

        local client = state.client
        local health = state.health_frac or common.health_fraction(client)
        local empty = out_of_ammo(state)
        local just_spawned = state.mind.spawnTime
            and common.elapsed_since(state.level.time, state.mind.spawnTime) <= 5000
        local needs_armour = (client.credits or 0) > 200 and client.weapon == "rifle"
            and not (client.hasUpgrade and (client:hasUpgrade("larmour")
                or client:hasUpgrade("marmour") or client:hasUpgrade("bsuit")))
        local needs_loadout = empty or just_spawned or needs_armour
        if not needs_loadout and health >= LOW_HEALTH_THRESHOLD then
            return STATUS_FAILURE
        end

        local distance = available_armoury(state)
        if not distance or (not needs_loadout and distance >= 500) then
            return STATUS_FAILURE
        end

        local medistat_distance = common.building_distance(state.mind, "medistat")
        if health < 1 and medistat_distance and medistat_distance <= 500 then
            local status = ctx:heal()
            if status ~= STATUS_FAILURE then
                return status
            end
        end

        local status = attempt_armoury(state, ctx)
        if status ~= STATUS_FAILURE then
            return status
        end

        return supply.resupply(state, ctx)
    end

    return supply
end

return M
