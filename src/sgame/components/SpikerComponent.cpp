#include "common/Common.h"
#include "SpikerComponent.h"

#include <glm/geometric.hpp>

static Log::Logger logger("sgame.spiker");

/** Delay between shots. */
constexpr int   COOLDOWN = 5000;
/** An estimate on how far away spikes are still relevant, used to upper bound computations.
    Satisfies SPIKE_RANGE * attrs->speed = attrs->lifetime (if you use correct units) */
constexpr float SPIKE_RANGE = 500.0f;
/** Bounding box scaling factor Used to improve friendly fire prevention. */
constexpr float SAFETY_TRACE_INFLATION = 3.0f;
SpikerComponent::SpikerComponent(
	Entity &entity, AlienBuildableComponent &r_AlienBuildableComponent)
	: SpikerComponentBase(entity, r_AlienBuildableComponent)
	, activeThinker(AT_NONE)
	, restUntil(0)
	, lastExpectedDamage(0.0f)
	, lastSensing(false)
	, shrinkAt(0)
	, raised(true)
	, fireAt(0) {
	// Construction uses the full raised bounds and remains damageable until it finishes.
	SetRaised(true, false);
	RegisterSlowThinker();
}

void SpikerComponent::HandleDamage(float amount, gentity_t* /*source*/, Util::optional<glm::vec3> /*location*/,
                                   Util::optional<glm::vec3> /*direction*/, int /*flags*/, meansOfDeath_t /*meansOfDeath*/) {
	// Target acquisition and firing are handled by Think so damage cannot bypass the raise cycle.
	if (amount > 0.0f && raised) {
		shrinkAt = level.time + 5000;
	}
}

bool SpikerComponent::CanTakeDamage() {
	return GetAlienBuildableComponent().GetBuildableComponent().GetState() == BuildableComponent::CONSTRUCTING || raised;
}

void SpikerComponent::HandlePowerDown() {
	shrinkAt = 0;
	SetRaised(true, false);
	G_SetIdleBuildableAnim(entity.oldEnt, BANIM_IDLE1);
	G_SetBuildableAnim(entity.oldEnt, BANIM_IDLE1, true);
}

void SpikerComponent::HandlePowerUp() {
	shrinkAt = 0;
	SetRaised(true, false);
	fireAt = level.time + 500;
}

void SpikerComponent::Think(int /*timeDelta*/) {
	if (!GetAlienBuildableComponent().GetBuildableComponent().Active()) {
		return;
	}
	auto targets = FindTargets();
	if (targets.empty()) {
		// SpawnBuildable sets the construct animation after component construction. Once
		// construction ends, start shrinking unless power-down is already active.
		int animation = entity.oldEnt->s.legsAnim & ~(ANIM_FORCEBIT | ANIM_TOGGLEBIT);
		if (!raised && animation != BANIM_POWERDOWN) {
			SetRaised(false, true);
		}
		lastExpectedDamage = 0.0f;
		lastSensing = false;
		if (raised && shrinkAt == 0) {
			shrinkAt = level.time + 5000;
		}
		if (raised && shrinkAt && level.time >= shrinkAt) {
			SetRaised(false, true);
		}
		return;
	}
	if (shrinkAt && level.time >= shrinkAt) {
		shrinkAt = 0;
	}
	if (!raised) {
		SetRaised(true, true);
		fireAt = level.time + 500;
	}
	if (level.time >= fireAt && level.time >= restUntil) {
		Fire();
	}
}

std::vector<gentity_t*> SpikerComponent::FindTargets() {
	std::vector<gentity_t*> targets;
	ForEntities<HealthComponent>([&](Entity& other, HealthComponent& health) {
		if (G_Team(other.oldEnt) == TEAM_NONE || G_OnSameTeam(entity.oldEnt, other.oldEnt) ||
			(other.oldEnt->flags & FL_NOTARGET) || !health.Alive() || other.Get<BuildableComponent>() ||
			G_Distance(entity.oldEnt, other.oldEnt) > SPIKE_RANGE || !G_LineOfSight(entity.oldEnt, other.oldEnt)) {
			return;
		}
		targets.push_back(other.oldEnt);
	});
	std::sort(targets.begin(), targets.end(), [&](gentity_t* a, gentity_t* b) { return G_Distance(entity.oldEnt, a) < G_Distance(entity.oldEnt, b); });
	return targets;
}

glm::vec3 SpikerComponent::AimDirection(gentity_t* target) {
	const missileAttributes_t* missile = BG_Missile(MIS_SPIKER);
	glm::vec3 start = VEC2GLM(entity.oldEnt->s.origin);
	glm::vec3 targetPoint = VEC2GLM(target->s.origin) +
		0.5f * (VEC2GLM(target->r.mins) + VEC2GLM(target->r.maxs));
	glm::vec3 targetVelocity(0.0f);
	if (target->client) {
		targetVelocity = VEC2GLM(target->client->ps.velocity);
	} else if (target->s.pos.trType == trType_t::TR_LINEAR) {
		targetVelocity = VEC2GLM(target->s.pos.trDelta);
	}
	if (missile->speed <= 0) {
		return glm::normalize(targetPoint - start);
	}

	float maxTime = missile->lifetime > 0 ? missile->lifetime * 0.001f : 2.0f;
	float flightTime = std::min(glm::length(targetPoint - start) / missile->speed, maxTime);
	glm::vec3 aimPoint = targetPoint;
	for (int i = 0; i < 6; ++i) {
		aimPoint = targetPoint + targetVelocity * flightTime;
		if (missile->trajectoryType == trType_t::TR_GRAVITY) {
			aimPoint.z += 0.5f * DEFAULT_GRAVITY * flightTime * flightTime;
		}
		flightTime = std::min(glm::length(aimPoint - start) / missile->speed, maxTime);
	}
	return glm::normalize(aimPoint - start);
}

void SpikerComponent::SetRaised(bool value, bool animate) {
	gentity_t* self = entity.oldEnt;
	BG_BuildableBoundingBox(BA_A_SPIKER, self->r.mins, self->r.maxs);
	if (!value) {
		// Keep the buildable attached to its support as it shrinks. The side
		// of the bounds facing the surface is determined by the placement normal.
		glm::vec3 normal = glm::abs(VEC2GLM(self->s.origin2));
		int axis = normal.y > normal.x ? 1 : 0;
		if (normal.z > normal[axis]) {
			axis = 2;
		}
		if (self->s.origin2[axis] < 0.0f) {
			self->r.mins[axis] = (int)(self->r.mins[axis] * BARRICADE_SHRINKPROP);
		} else {
			self->r.maxs[axis] = (int)(self->r.maxs[axis] * BARRICADE_SHRINKPROP);
		}
		// CONTENTS_ITEM keeps it targetable for deconstruction/status traces
		// without blocking player movement or weapon traces while down.
		self->r.contents = CONTENTS_ITEM;
		if (animate) {
			G_SetBuildableAnim(self, BANIM_POWERDOWN, true);
			G_SetIdleBuildableAnim(self, BANIM_IDLE_UNPOWERED);
		}
		shrinkAt = 0;
	} else {
		self->r.contents = CONTENTS_BODY;
		// Growing into a player can leave their collision box embedded in the
		// spiker. Lift any overlapping clients onto the newly raised surface.
		vec3_t fullMins, fullMaxs;
		BG_BuildableBoundingBox(BA_A_SPIKER, fullMins, fullMaxs);
		glm::vec3 boxMins = VEC2GLM(fullMins) + VEC2GLM(self->s.origin);
		glm::vec3 boxMaxs = VEC2GLM(fullMaxs) + VEC2GLM(self->s.origin);
		trap_LinkEntity(self);
		int players[MAX_CLIENTS];
		int playerCount = trap_EntitiesInBox(GLM4READ(boxMins), GLM4READ(boxMaxs), players, MAX_CLIENTS);
		trap_UnlinkEntity(self);
		glm::vec3 pushDirection = glm::normalize(VEC2GLM(self->s.origin2));
		glm::vec3 spikerMaxs = VEC2GLM(fullMaxs);
		glm::vec3 spikerMins = VEC2GLM(fullMins);
		float spikerEdge = glm::dot(VEC2GLM(self->s.origin), pushDirection);
		for (int axis = 0; axis < 3; ++axis) {
			spikerEdge += pushDirection[axis] >= 0.0f ? pushDirection[axis] * spikerMaxs[axis]
				: pushDirection[axis] * spikerMins[axis];
		}
		for (int i = 0; i < playerCount; ++i) {
			gentity_t* player = &g_entities[players[i]];
			if (!player->client || player->client->pers.connected != CON_CONNECTED ||
				player->r.absmin[0] >= boxMaxs[0] || player->r.absmax[0] <= boxMins[0] ||
				player->r.absmin[1] >= boxMaxs[1] || player->r.absmax[1] <= boxMins[1] ||
				player->r.absmin[2] >= boxMaxs[2] || player->r.absmax[2] <= boxMins[2]) {
				continue;
			}
			glm::vec3 origin = VEC2GLM(player->client->ps.origin);
			glm::vec3 playerCenter = origin + 0.5f * (VEC2GLM(player->r.mins) + VEC2GLM(player->r.maxs));
			glm::vec3 playerHalfSize = 0.5f * (VEC2GLM(player->r.maxs) - VEC2GLM(player->r.mins));
			float playerRadius = glm::dot(glm::abs(pushDirection), playerHalfSize);
			float distance = std::max(0.0f, spikerEdge - (glm::dot(playerCenter, pushDirection) - playerRadius) + 1.0f);
			glm::vec3 destination = origin + distance * pushDirection;
			trace_t trace;
			trap_Trace(&trace, origin, VEC2GLM(player->r.mins), VEC2GLM(player->r.maxs), destination,
				player->num(), MASK_PLAYERSOLID, 0);
			if (!trace.startsolid && trace.fraction == 1.0f) {
				G_SetOrigin(player, destination);
				VectorCopy(destination, player->client->ps.origin);
				trap_LinkEntity(player);
			}
		}
		trap_LinkEntity(self);
		if (animate) {
			G_SetBuildableAnim(self, BANIM_POWERUP, true);
			G_SetIdleBuildableAnim(self, BANIM_IDLE1);
		}
	}
	trap_LinkEntity(self);
	raised = value;
}

// TODO: Use a proper trajectory trace, once available, to ensure friendly buildables are never hit.
bool SpikerComponent::SafeToShoot(glm::vec3 direction) {
	const missileAttributes_t* ma = BG_Missile(MIS_SPIKER);
	float missileSize = (float)ma->size;
	trace_t trace;
	glm::vec3 end = VEC2GLM( entity.oldEnt->s.origin ) + (SPIKE_RANGE * direction);

	// Test once with normal and once with inflated missile bounding box.
	// TODO: Consider using G_Trace2 - entities overlapping the trace at the start are sometimes ignored
	for (float traceSize : {missileSize, missileSize * SAFETY_TRACE_INFLATION}) {
		glm::vec3 mins, maxs;
		mins[0] = mins[1] = mins[2] = -traceSize;
		maxs[0] = maxs[1] = maxs[2] =  traceSize;
		trap_Trace( &trace, VEC2GLM(entity.oldEnt->s.origin), mins, maxs, end, entity.oldEnt->num(), ma->clipmask, 0 );
		gentity_t* hit = &g_entities[trace.entityNum];

		if (hit && G_OnSameTeam(entity.oldEnt, hit)) {
			return false;
		}
	}

	return true;
}

bool SpikerComponent::Fire() {
	gentity_t* self = entity.oldEnt;
	if (level.time < restUntil || SPIKER_MISSILES <= 0) {
		return false;
	}

	std::vector<glm::vec3> safeTargets;
	for (gentity_t* target : FindTargets()) {
		glm::vec3 direction = AimDirection(target);
		if (SafeToShoot(direction)) {
			safeTargets.push_back(direction);
		}
	}

	// If target-directed paths are blocked, find safe upper-hemisphere paths. These shots
	// still count toward the fixed volley, although they may miss an enemy.
	if (safeTargets.empty()) {
		glm::vec3 zenith = glm::normalize(VEC2GLM(self->s.origin2));
		glm::vec3 axis = glm::cross(zenith, glm::vec3(0, 0, 1));
		if (glm::length(axis) < 0.01f) {
			axis = {1, 0, 0};
		} else {
			axis = glm::normalize(axis);
		}
		glm::vec3 side = glm::normalize(glm::cross(zenith, axis));
		for (int attempt = 0; attempt < 512 && safeTargets.empty(); ++attempt) {
			float a = BG_crandom();
			float b = BG_crandom();
			glm::vec3 direction = glm::normalize(zenith + std::abs(a) * axis + std::abs(b) * side);
			if (SafeToShoot(direction)) {
				safeTargets.push_back(direction);
			}
		}
	}
	if (safeTargets.empty()) {
		return false;
	}

	G_SetBuildableAnim(self, BANIM_ATTACK1, false);
	GetBuildableComponent().ProtectAnimation(COOLDOWN);
	for (int i = 0; i < SPIKER_MISSILES; ++i) {
		G_SpawnDumbMissile(MIS_SPIKER, self, VEC2GLM(self->s.origin), safeTargets[i % safeTargets.size()]);
	}

	restUntil = level.time + COOLDOWN;
	RegisterSlowThinker();
	return true;
}

void SpikerComponent::RegisterFastThinker() {
	if (activeThinker == AT_FAST) {
		return;
	}

	GetAlienBuildableComponent().GetBuildableComponent().GetThinkingComponent().UnregisterActiveThinker();
	GetAlienBuildableComponent().GetBuildableComponent().REGISTER_THINKER(
		Think, ThinkingComponent::SCHEDULER_AVERAGE, 50);
	activeThinker = AT_FAST;
}

void SpikerComponent::RegisterSlowThinker() {
	if (activeThinker == AT_SLOW) {
		return;
	}

	GetAlienBuildableComponent().GetBuildableComponent().GetThinkingComponent().UnregisterActiveThinker();
	GetAlienBuildableComponent().GetBuildableComponent().REGISTER_THINKER(
		Think, ThinkingComponent::SCHEDULER_AVERAGE, 500);
	activeThinker = AT_SLOW;
}
