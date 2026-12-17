/*
===========================================================================

Unvanquished GPL Source Code
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of the Unvanquished GPL Source Code (Unvanquished Source Code).

Unvanquished is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Unvanquished is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Unvanquished; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA

===========================================================================
*/

/*
======================
src/sgame/sg_bot_local.h

This file contains the headers of the internal functions used by bot only.
======================
*/

#ifndef BOT_LOCAL_H_
#define BOT_LOCAL_H_

#include "sg_local.h"
#include "sg_bot_ai_types.h"

#include <bitset>

enum class navMeshStatus_t
{
	UNINITIALIZED,
	GENERATING,
	LOAD_FAILED,
	LOADED,
};
extern navMeshStatus_t navMeshLoaded;

class botTarget_t
{
public:
	botTarget_t& operator=(const gentity_t *ent);
	botTarget_t& operator=( glm::vec3 pos );
	void clear();
	entityType_t getTargetType() const;
	bool isValid() const;
	// checks if the target is a position
	bool targetsCoordinates() const;
	// checks if target is an entity, isn't recycled yet
	// and is still alive
	bool targetsValidEntity() const;
	// note you should use "targetsValidEntity" along with this
	const gentity_t *getTargetedEntity() const;
	// note if you don't check with "isValid" first, you may
	// have garbage as a result
	glm::vec3 getPos() const;
private:
	GentityConstRef ent;
	glm::vec3 coord;
	enum class targetType { EMPTY, COORDS, ENTITY } type;
};

struct botMemory_t;

struct botVisibilitySearch_t
{
	GentityConstRef target = nullptr;
	glm::vec3 targetPosition = {};
	glm::vec3 botPosition = {};
	botNavPoint_t point = {};
	int nextSearchTime = 0;
	int candidateOffset = 0;
	int species = 0;
	int weapon = 0;
	bool jetpack = false;
	bool found = false;
};

namespace Lua
{
struct AILuaNode_t;

struct BotActionTraceInfo
{
	const char *actionName;
	const char *sourceName;
	int sourceLine;
};

struct AIBotActionWrapper
{
	bool used = false;
	AIActionNode_t action = {};
};

struct BotBehaviorState
{
	AILuaNode_t *ownerNode = nullptr;
	AIBotActionWrapper actions[ 2 ];
	int activeAction = 0;
	char activeActionName[ MAX_QPATH ] = "";
	char activeActionSource[ MAX_QPATH ] = "";
	int activeActionLine = 0;
	BotActionTraceInfo traceInfo = { activeActionName, activeActionSource, 0 };
};

const BotActionTraceInfo *GetBotActionTraceInfo( const botMemory_t& memory );
}

enum class botTraceBackend_t
{
	NONE,
	BT,
	LUA,
};

enum class botTraceStateKind_t
{
	NONE,
	RUNNING,
	ROOT_SUCCESS,
	ROOT_FAILURE,
};

struct botTraceDescriptor_t
{
	botTraceBackend_t backend = botTraceBackend_t::NONE;
	botTraceStateKind_t stateKind = botTraceStateKind_t::NONE;
	char behavior[ MAX_QPATH ] = "";
	char actionName[ MAX_QPATH ] = "";
	char sourceName[ MAX_QPATH ] = "";
	int sourceLine = 0;
};

struct botGoalAndDistance_t
{
	botTarget_t goal;
	float distance;
};

#define MAX_ENEMY_QUEUE 32
struct enemyQueueElement_t
{
	gentity_t *ent;
	int        timeFound;
};

struct enemyQueue_t
{
	enemyQueueElement_t enemys[ MAX_ENEMY_QUEUE ];
	int front;
	int back;
};

// boolean flags that tells which skill (compétence) the bot has.
//
// When you add a skill, add it to the skill tree in sg_bot_skilltree.cpp and
// change the number of skillpoint a bot has in BotDetermineSkills
enum bot_skill
{
	// movement skills
	BOT_B_BASIC_MOVEMENT, // doesn't do anything as of now
	BOT_A_SMALL_JUMP_ON_ATTACK, // small aliens (dretch and mantis) do jump from time to time when attacking, this helps dodging
	BOT_A_MARA_JUMP_ON_ATTACK, // marauder jumps when in a fight
	BOT_A_STRAFE_ON_ATTACK, // strafe when attacking to dodge bullets better
	BOT_A_LEAP_ON_ATTACK, // mantis
	BOT_A_POUNCE_ON_ATTACK, // dragoon and adv dragoon
	BOT_A_TYRANT_CHARGE_ON_ATTACK,
	BOT_A_ATTACK_FROM_BEHIND, // attempt to strafe behind a human target while attacking
	BOT_H_EVASION_ORBIT,
	BOT_H_EVASION_MATADOR,
	BOT_H_EVASION_BURST,

	// situation awareness and survival
	BOT_B_PAIN, // basic awareness: notice an enemy if it bites you, or shoots at you
	BOT_A_FAST_FLEE,
	BOT_H_FAST_FLEE,
	BOT_A_SAFE_BARBS, // don't barb yourself as adv goon
	BOT_H_MEDKIT, // knows the medkit even exist

	// fighting skills
	BOT_B_BASIC_FIGHT, // doesn't do anything as of now
	BOT_B_FAST_AIM,
	BOT_A_AIM_HEAD,
	BOT_A_AIM_BARBS, // precisely target barbs
	BOT_H_PREDICTIVE_AIM, // predict where to aim depending on weapon and enemy speed
	BOT_H_LCANNON_TRICKS,

	BOT_NUM_SKILLS
};

using skillSet_t = std::bitset<BOT_NUM_SKILLS>;

enum botJetpackState_t
{
	BOT_JETPACK_NONE,
	BOT_JETPACK_NAVCON_WAITING,
	BOT_JETPACK_NAVCON_FLYING,
	BOT_JETPACK_NAVCON_LANDING,
};

#define MAX_NODE_DEPTH 20
struct AIBehaviorTree_t;
struct AIGenericNode_t;
struct botEvasionState_t
{
	int side = 1;
	int targetNum = -1;
	int nextSwitchTime = 0;
	int maneuver = 1;
	int lastTargetSampleTime = 0;
	int lastJumpTime = -9999;
	glm::vec2 lastTargetVelocity = {};
	glm::vec2 targetAcceleration = {};
};

struct botMemory_t
{
	// Permanent memory {
		int         skillLevel;
		skillSet_t  skillSet; // boolean flags
		std::string skillSetExplaination;
	// }

	// Reinitialized on behavior change {
		AIBehaviorTree_t* behaviorTree;

		Util::optional<glm::vec3> userSpecifiedPosition;
		Util::optional<int> userSpecifiedClientNum;
	// }

	// Alive state, reset when bot spawns {
		int spawnTime;
		int lastThink;
		int overloadTargetPurchase;
		int weaponRecoveryRetryTime;

		int stuckTime;
		glm::vec3 stuckPosition;

		int         futureAimTime;
		int         futureAimTimeInterval;
		glm::vec3   futureAimBaseDeltaAngles;
		glm::vec3   futureAim;

		enemyQueue_t enemyQueue;
		int enemyLastSeen;
		GentityConstRef abandonedEnemy;
		int abandonedEnemyUntil;
		int painTime; // level.time of the last time the bot was shot
		int seenEnemyTime; // level.time of the last time the bot had a visible enemy

		bool exhausted;

		botEvasionState_t evasion;
	// }

	// Behavior-specific state. Reset when the bot spawns or the behavior is changed {
		AIGenericNode_t* currentNode;
		BoundedVector<AIGenericNode_t*, MAX_NODE_DEPTH> runningNodes;
		Lua::BotBehaviorState luaBehaviorState;
		botTraceDescriptor_t previousTrace;
		bool previousTraceInitialized;
		botTraceDescriptor_t lastFailureTrace;
		bool lastFailureTraceInitialized;

		botTarget_t goal;
		// Temporary navigation point used while approaching an entity goal.
		// This lets combat continue to target the entity while movement heads
		// for a visibility position.
		botTarget_t navigationGoal;
		botVisibilitySearch_t visibilitySearch;

		int myTimer;
		int buildCooldownUntil;
		int followNextSampleTime;
		int followPathFailureSince;

private:
		botNavCmd_t m_nav;
public:
		int lastNavconTime;
		int lastNavconDistance;
		bool navigationDevolveAttempted;
		bool hasOffmeshGoal;
	// }

	// Reset every frame *while alive*. Reset when behavior changes. Settable by BT
	bool shrikeCombatFlight; // refreshed while a combat dive is safe
	int blackboardTransient; // queryable by other bots

	// Transient caches. These are populated before each think and valid for only one frame {
		botGoalAndDistance_t bestEnemy;
		botGoalAndDistance_t closestDamagedBuilding; // friendly only

	botJetpackState_t jetpackState;

		// For allied buildable types: closest alive and active buildable
		// For enemy buildable types: closest alive buildable with a tag beacon
		botGoalAndDistance_t closestBuildings[ BA_NUM_BUILDABLES ];
	// }

	// Scratch area, reset each frame {
		// The bot's "output" (movement and attacks)
		usercmd_t cmdBuffer;

private:
		bool wantSprinting = false;
public:
	// }

	// Functions
	botNavCmd_t const& nav() const { return m_nav; };
	botTarget_t const& navGoal() const { return navigationGoal; }
	void clearNavGoal() { navigationGoal.clear(); }
	void willSprint( bool enable );
	void doSprint( int jumpCost, int stamina, usercmd_t& cmd );
	void clearNav() { m_nav = {}; }
	void setGoal( botTarget_t target, bool direct ) { goal = target; m_nav.directPathToGoal = direct; }
	void setHasOffmeshGoal( bool val ) { hasOffmeshGoal = val; }
	friend void G_BotThink( gentity_t * );
	friend bool BotChangeGoal( gentity_t *, botTarget_t );
};

void G_Bot_ResetBehaviorState( botMemory_t &memory );

struct NavgenConfig;
navMeshStatus_t G_BotSetupNav( const NavgenConfig &config, class_t species );
void G_BotShutdownNav();
bool G_BotReloadGeneratedNavmeshes( const std::bitset<PCL_NUM_CLASSES> &classes );
bool G_BotFindRoute( int botClientNum, const botRouteTarget_t *target, bool allowPartial );
bool G_BotProjectPoint( int botClientNum, const glm::vec3 &position,
                       const glm::vec3 &extents, botNavPoint_t &point );
// Install the first complete route to the supplied points; failed tests leave
// the current corridor intact. Returns the selected index, or -1.
int G_BotFindRouteToPoints( int botClientNum, const botNavPoint_t *points, int count );
bool G_BotPathNextCorner( int botClientNum, glm::vec3 &result );
void G_BotUpdatePath( int botClientNum, const botRouteTarget_t *target, botNavCmd_t *cmd );
bool G_IsBotOverNavcon( int botClientNum );
bool G_BotNavTrace( int botClientNum, botTrace_t *botTrace, const glm::vec3& start, const glm::vec3& end );
glm::vec3 ProjectPointOntoVector( const glm::vec3 &point, const glm::vec3 &linePoint1, const glm::vec3 &linePoint2 );

#endif
