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

#include "common/Common.h"
#include "sg_bot_public.h"
#include "sg_bot_util.h"
#include "botlib/bot_types.h"
#include "botlib/bot_local.h"
#include "botlib/bot_api.h"
#include "shared/bot_nav_shared.h"
#include "shared/navgen/navgen.h"
#include "Entities.h"

#include "shared/bg_gameplay.h"

#include <algorithm>
#include <glm/geometric.hpp>
#include <glm/gtx/norm.hpp>

//trace distance to trigger AI obstacled avoiding procedures.
//this is a constant as fiddling with this value will impact both
//server performance and efficiency of AI obstacle procedures.
constexpr float BOT_OBSTACLE_AVOID_RANGE = 20.0f;
constexpr float BOT_TEAMMATE_MIN_SPEED = 50.0f;

static void TraceBotMoveFailure( gentity_t *self, const char *reason )
{
	if ( G_BotTraceClient() != self->num() )
	{
		return;
	}

	const char *action = "unknown";
	if ( self->botMind->currentNode && self->botMind->currentNode->type == AINode_t::ACTION_NODE )
	{
		const AIActionNode_t *actionNode =
			reinterpret_cast<const AIActionNode_t *>( self->botMind->currentNode );
		action = actionNode->name;
	}

	glm::vec3 target = self->botMind->goal.isValid()
		? self->botMind->goal.getPos() : VEC2GLM( self->s.origin );
	Log::defaultLogger.WithoutSuppression().Notice(
		"bot %d navigation %s movement failed: %s (target %.0f %.0f %.0f%s)",
		self->num(), action, reason, target.x, target.y, target.z,
		self->botMind->goal.isValid() ? "" : ", invalid" );
}

static bool BotDevolveIfNavigationBlocked( gentity_t *self, int stuckTime )
{
	class_t currentClass = static_cast<class_t>( self->client->ps.stats[ STAT_CLASS ] );

	switch ( currentClass )
	{
	case PCL_ALIEN_LEVEL3_UPG:
	case PCL_ALIEN_LEVEL4:
		break;
	default:
		// Allow a later evolution back into a supported class to try again.
		self->botMind->navigationDevolveAttempted = false;
		return false;
	}

	constexpr int softStuckThreshold = 5000;
	if ( stuckTime <= softStuckThreshold || self->botMind->navigationDevolveAttempted )
	{
		return false;
	}

	self->botMind->navigationDevolveAttempted = true;

	constexpr class_t mostMobileClass = PCL_ALIEN_LEVEL0;
	class_t navClass = NavmeshForClass( mostMobileClass, false );
	NavData_t *nav = nullptr;
	for ( int i = 0; i < numNavData; ++i )
	{
		if ( BotNavData[ i ].species == navClass )
		{
			nav = &BotNavData[ i ];
			break;
		}
	}

	if ( !nav || !nav->query )
	{
		return false;
	}

	botRouteTarget_t routeTarget;
	if ( !self->botMind->goal.isValid() )
	{
		return false;
	}
	BotTargetToRouteTarget( self, self->botMind->goal, &routeTarget );

	dtQueryFilter filter;
	filter.setIncludeFlags( POLYFLAGS_WALK );
	filter.setExcludeFlags( 0 );
	rVec start( VEC2GLM( self->s.origin ) );
	rVec target( glm::vec3( routeTarget.pos[ 0 ], routeTarget.pos[ 1 ], routeTarget.pos[ 2 ] ) );
	rVec startExtents( 640, 996, 640 );
	rVec targetExtents( routeTarget.polyExtents[ 0 ] + 32,
	                    routeTarget.polyExtents[ 1 ] + 96,
	                    routeTarget.polyExtents[ 2 ] + 32 );
	dtPolyRef startRef = 0;
	dtPolyRef targetRef = 0;
	rVec nearestStart, nearestTarget;
	if ( dtStatusFailed( nav->query->findNearestPoly( start, startExtents, &filter,
	                                                 &startRef, nearestStart ) ) || !startRef
	  || dtStatusFailed( nav->query->findNearestPoly( target, targetExtents, &filter,
	                                                 &targetRef, nearestTarget ) ) || !targetRef )
	{
		return false;
	}

	dtPolyRef path[ MAX_BOT_PATH ];
	int pathCount = 0;
	dtStatus status = nav->query->findPath( startRef, targetRef, nearestStart, nearestTarget,
	                                        &filter, path, &pathCount, MAX_BOT_PATH );
	if ( dtStatusFailed( status ) || dtStatusDetail( status, DT_PARTIAL_RESULT )
	  || dtStatusDetail( status, DT_BUFFER_TOO_SMALL ) || !pathCount
	  || path[ pathCount - 1 ] != targetRef )
	{
		return false;
	}

	return BotEvolveToClass( self, mostMobileClass );
}

// Find an escape direction for a stuck bot. Try all four horizontal directions
// and prefer the clearest one whose projected landing is not lethal.
static bool BotFindStuckRecoveryDirection( gentity_t *self, glm::vec3 &direction )
{
	class_t pClass = static_cast<class_t>( self->client->ps.stats[ STAT_CLASS ] );
	glm::vec3 mins, maxs;
	BG_BoundingBox( pClass, &mins, &maxs, nullptr, nullptr, nullptr );
	glm::vec3 origin = VEC2GLM( self->client->ps.origin );
	float yaw = DEG2RAD( self->client->ps.viewangles[ YAW ] );
	glm::vec3 forward( cosf( yaw ), sinf( yaw ), 0.0f );
	glm::vec3 right( -forward.y, forward.x, 0.0f );
	glm::vec3 candidates[] = { forward, -forward, right, -right };
	float bestClearance = -1.0f;
	int rotation = ( level.time / 500 ) % 4;

	for ( int i = 0; i < 4; ++i )
	{
		glm::vec3 candidate = candidates[ ( i + rotation ) % 4 ];
		glm::vec3 stepEnd = origin + 2.0f * BOT_OBSTACLE_AVOID_RANGE * candidate;

		trace_t moveTrace;
		trap_Trace( &moveTrace, origin, mins, maxs, stepEnd, self->num(), MASK_PLAYERSOLID, 0 );

		// Probe down beyond the immediate ledge. An unknown landing is allowed:
		// stuck recovery takes a leap of faith when the trace cannot prove death.
		glm::vec3 downEnd = stepEnd - glm::vec3( 0.0f, 0.0f, 2048.0f );
		trace_t landingTrace;
		trap_Trace( &landingTrace, stepEnd, mins, maxs, downEnd, self->num(), MASK_PLAYERSOLID, 0 );
		if ( landingTrace.fraction < 1.0f && !landingTrace.startsolid && !landingTrace.allsolid
		  && !( landingTrace.surfaceFlags & SURF_NODAMAGE ) )
		{
			float dropHeight = origin.z - landingTrace.endpos[ 2 ];
			if ( dropHeight > 0.0f )
			{
				float fallDistance = 2.0f * self->client->ps.gravity * dropHeight * 0.0001f;
				float damageFraction = ( fallDistance - MIN_FALL_DISTANCE ) /
					( MAX_FALL_DISTANCE - MIN_FALL_DISTANCE );
				damageFraction = Math::Clamp( damageFraction, 0.0f, 1.0f );
				int damage = static_cast<int>( BG_Class( pClass )->health * BG_Class( pClass )->fallDamage *
					damageFraction );
				if ( damage >= Entities::HealthOf( self ) )
				{
					continue;
				}
			}
		}

		float clearance = moveTrace.fraction;
		if ( clearance > bestClearance )
		{
			bestClearance = clearance;
			direction = candidate;
		}
	}

	return bestClearance >= 0.0f;
}

static void BotSeek( gentity_t *self, const glm::vec3 &direction );

//tells if all navmeshes loaded successfully
// Only G_BotNavInit and G_BotNavCleanup should set it
navMeshStatus_t navMeshLoaded = navMeshStatus_t::UNINITIALIZED;

/*
===========================
Navigation Mesh Generation
===========================
*/

static Cvar::Cvar<int> g_bot_navgen_maxThreads(
	"g_bot_navgen_maxThreads", "Number of background threads to use when generating navmeshes. 0 for main thread",
	Cvar::NONE, 1);

// blocks the main thread!
std::bitset<PCL_NUM_CLASSES> G_BlockingGenerateNavmesh( std::bitset<PCL_NUM_CLASSES> classes )
{
	std::string mapName = Cvar::GetValue( "mapname" );
	NavmeshGenerator navgen;
	navgen.LoadMapAndEnqueueTasks( mapName, classes );
	navgen.StartBackgroundThreads( g_bot_navgen_maxThreads.Get() );
	navgen.WaitInMainThread( []( float ) {} );
	return navgen.WrittenMeshes();
}

// TODO: Latch(), when supported in gamelogic
Cvar::Cvar<bool> g_bot_navmeshReduceTypes(
	"g_bot_navmeshReduceTypes", "generate/use fewer navmeshes by sharing meshes between similar species",
	Cvar::NONE, false);

static Cvar::Range<Cvar::Cvar<int>> msecPerFrame(
	"g_bot_navgen_msecPerFrame", "time budget per frame for single-threaded navmesh generation",
	Cvar::NONE, 20, 1, 1500 );

static Cvar::Cvar<int> frameToggle("g_bot_navgen_frame", "FOR INTERNAL USE", Cvar::NONE, 0);
static Cvar::Cvar<bool> g_bot_autocrouch("g_bot_autocrouch", "whether bots should crouch when they detect an obstacle", Cvar::NONE, true);

static NavmeshGenerator navgen;
bool usingBackgroundThreads;
static std::unique_ptr<NavgenTask> generatingNow; // used if generating on the main thread
static int nextLogTime;

static void G_BotBackgroundNavgenShutdown()
{
	navgen.~NavmeshGenerator();
	new (&navgen) NavmeshGenerator();
	generatingNow.reset();
}

// Returns true if done
static bool MainThreadBackgroundNavgen()
{
	int stopTime = Sys::Milliseconds() + msecPerFrame.Get();

	if ( !generatingNow )
	{
		generatingNow = navgen.PopTask();
		if ( !generatingNow )
		{
			return true;
		}
	}

	// HACK: if the game simulation time gets behind the real time, the server runs a bunch of
	// game frames within one server frame to catch up. If we do a lot of navgen then it can't
	// catch up which may lead to a cascade of very long server frames. What we want to do is
	// one navgen slice per *server frame*, not per game frame. There doesn't seem to be any API
	// for the server frame count, so put a command in the command buffer and check for the
	// next server frame by seeing whether it has executed.
	static int lastToggle = -12345;
	if ( lastToggle == frameToggle.Get() )
	{
		return false;
	}
	lastToggle = frameToggle.Get();
	trap_SendConsoleCommand( "toggle g_bot_navgen_frame" );

	while ( Sys::Milliseconds() < stopTime )
	{
		if ( navgen.Step( *generatingNow ) )
		{
			generatingNow->context.DoMainThreadTasks();
			generatingNow.reset();
			break;
		}
	}

	return false;
}

void G_BotBackgroundNavgen()
{
	if ( navMeshLoaded != navMeshStatus_t::GENERATING )
	{
		return;
	}

	bool done;

	if ( usingBackgroundThreads )
	{
		done = navgen.ThreadsDone();
		navgen.HandleFinishedTasks();
	}
	else
	{
		done = MainThreadBackgroundNavgen();
	}

	if ( done )
	{
		G_BotBackgroundNavgenShutdown();

		navMeshLoaded = navMeshStatus_t::UNINITIALIZED; // HACK: make G_BotNavInit not return at the start
		G_BotNavInit( 0 );

		if ( navMeshLoaded == navMeshStatus_t::LOAD_FAILED )
		{
			trap_SendServerCommand( -1, "print_tr " QQ( N_( "^1Bot navmesh generation failed!" ) ) );
			G_BotDelAllBots();
		}
		else
		{
			ASSERT_EQ( navMeshLoaded, navMeshStatus_t::LOADED );
			// Bots on spectate will now join in their think function
		}
	}
	else if ( level.time > nextLogTime )
	{
		std::string percent = std::to_string( int(navgen.FractionComplete() * 100) );
		trap_SendServerCommand( -1, va( "print_tr %s %s",
			QQ( N_( "Server: generating bot navigation meshes... $1$%" ) ), percent.c_str() ) );
		nextLogTime = level.time + 10000;
	}
}

/*
========================
Navigation Mesh Loading
========================
*/

extern void BotAddSavedObstacles();
// FIXME: use nav handle instead of classes
// see g_bot_navgen_onDemand for meaning of generateNeeded
void G_BotNavInit( int generateNeeded )
{
	if ( navMeshLoaded != navMeshStatus_t::UNINITIALIZED )
	{
		return;
	}

	Log::Notice( "==== Bot Navigation Initialization ====" );
	if ( g_bot_navmeshReduceTypes.Get() )
	{
		Log::Notice( "Using approximate navmesh substitutions for similar classes to reduce number"
		             " of navmeshes needed (g_bot_navmeshReduceTypes)" );
	}

	std::bitset<PCL_NUM_CLASSES> missing;
	std::string mapName = Cvar::GetValue( "mapname" );
	NavgenConfigs configs = ReadNavgenConfigs( mapName );

	for ( class_t i : RequiredNavmeshes( g_bot_navmeshReduceTypes.Get() ) )
	{
		switch ( G_BotSetupNav( configs[i], i ) )
		{
		case navMeshStatus_t::UNINITIALIZED:
			if ( generateNeeded )
			{
				missing[ i ] = true;
				break;
			}
			DAEMON_FALLTHROUGH;
		case navMeshStatus_t::LOAD_FAILED:
			Log::Warn( "Cannot load navigation mesh file for %s", BG_Class( i )->name );
			navMeshLoaded = navMeshStatus_t::LOAD_FAILED;
			G_BotShutdownNav();
			return;
		case navMeshStatus_t::LOADED:
			break;
		case navMeshStatus_t::GENERATING:
			ASSERT_UNREACHABLE();
		}
	}

	if ( missing.any() )
	{
		G_BotShutdownNav(); // TODO: allow shutdown/load of individual species

		if ( generateNeeded == -1 )
		{
			G_BlockingGenerateNavmesh( missing );
			return G_BotNavInit( 0 );
		}
		else
		{
			ASSERT( !generatingNow );
			navgen.LoadMapAndEnqueueTasks( mapName, missing );
			usingBackgroundThreads = g_bot_navgen_maxThreads.Get() > 0;

			if ( usingBackgroundThreads )
			{
				navgen.StartBackgroundThreads( g_bot_navgen_maxThreads.Get() );
			}

			navMeshLoaded = navMeshStatus_t::GENERATING;
			return;
		}
	}

	navMeshLoaded = navMeshStatus_t::LOADED;
	BotAddSavedObstacles();
	G_BotLoadNavconLua();
}

void G_BotNavCleanup()
{
	G_BotShutdownNav();
	G_BotBackgroundNavgenShutdown();
	navMeshLoaded = navMeshStatus_t::UNINITIALIZED;
}

/*
========================
Bot Navigation Querys
========================
*/

static float RadiusFromBounds2D( const glm::vec3& mins, const glm::vec3& maxs )
{
	float rad1s = Square( mins[0] ) + Square( mins[1] );
	float rad2s = Square( maxs[0] ) + Square( maxs[1] );
	return sqrtf( std::max( rad1s, rad2s ) );
}

float BotGetGoalRadius( const gentity_t *self )
{
	botTarget_t &t = self->botMind->goal;
	glm::vec3 self_mins = VEC2GLM( self->r.mins );
	glm::vec3 self_maxs = VEC2GLM( self->r.maxs );

	if ( !t.isValid() )
	{
		return RadiusFromBounds2D( self_mins, self_maxs ) + BOT_OBSTACLE_AVOID_RANGE;
	}

	if ( t.targetsCoordinates() )
	{
		// we check the coord to be (almost) in our bounding box
		return RadiusFromBounds2D( self_mins, self_maxs ) + BOT_OBSTACLE_AVOID_RANGE;
	}

	const gentity_t *target = t.getTargetedEntity();
	if ( !target )
	{
		return RadiusFromBounds2D( self_mins, self_maxs ) + BOT_OBSTACLE_AVOID_RANGE;
	}
	if ( target->s.modelindex == BA_H_MEDISTAT || target->s.modelindex == BA_A_BOOSTER )
	{
		// we want to be quite close to medistat.
		// TODO(freem): is this really what we want for booster?
		return self->r.maxs[0] + target->r.maxs[0];
	}

	return RadiusFromBounds2D( VEC2GLM( target->r.mins ), VEC2GLM( target->r.maxs ) )
	       + RadiusFromBounds2D( self_mins, self_maxs ) + BOT_OBSTACLE_AVOID_RANGE;
}

bool GoalInRange( const gentity_t *self, float r )
{
	gentity_t *ent = nullptr;

	if ( !self->botMind->goal.isValid() )
	{
		return false;
	}

	if ( self->botMind->goal.targetsCoordinates() )
	{
		// We handle the z direction here differently,
		// to still count standing over a turret on the
		// target point or sitting next to a buildable
		// counts as a "we have reached our destination".
		glm::vec3 deltaPos = VEC2GLM( self->s.origin ) - self->botMind->nav().tpos;
		return Length2D( deltaPos ) < r
				&& fabsf( deltaPos.z ) <= 90;
	}

	while ( ( ent = G_IterateEntitiesWithinRadius( ent, VEC2GLM( self->s.origin ), r ) ) )
	{
		if ( ent == self->botMind->goal.getTargetedEntity() )
		{
			return true;
		}
	}

	return false;
}

float DistanceToGoal2DSquared( const gentity_t *self )
{
	glm::vec3 vec = self->botMind->goal.getPos() - VEC2GLM( self->s.origin );

	return Square( vec[ 0 ] ) + Square( vec[ 1 ] );
}

float DistanceToGoal( const gentity_t *self )
{
	glm::vec3 targetPos = self->botMind->goal.getPos();
	glm::vec3 selfPos = VEC2GLM( self->s.origin );
	return glm::distance( selfPos, targetPos );
}

float DistanceToGoalSquared( const gentity_t *self )
{
	glm::vec3 targetPos = self->botMind->goal.getPos();
	glm::vec3 selfPos = VEC2GLM( self->s.origin );
	return glm::distance2( selfPos, targetPos );
}

bool BotPathIsWalkable( const gentity_t *self, botTarget_t target )
{
	botTrace_t trace;

	glm::vec3 viewNormal = BG_GetClientNormal( &self->client->ps );
	glm::vec3 selfPos = VEC2GLM( self->s.origin ) + self->r.mins[2] * viewNormal;

	if ( !G_BotNavTrace( self->s.number, &trace, selfPos, target.getPos() ) )
	{
		return false;
	}

	return trace.frac >= 1.0f;
}

/*
========================
Local Bot Navigation
========================
*/

bool BotTraceForFloor( gentity_t *self, botMoveDir_t dir )
{
	// this is using a daemon trace to a solid surface
	// another feasible method might be to do a recast navmesh trace
	trace_t trace;
	glm::vec3 dirVec;
	glm::vec3 viewangles = VEC2GLM( self->client->ps.viewangles );
	viewangles[ PITCH ] = 0.f;
	AngleVectors( viewangles, &dirVec, nullptr, nullptr );
	// we only handle a subset of the possible values of the bitfield `dir`
	if ( dir == MOVE_BACKWARD )
	{
		dirVec.x = -dirVec.x;
		dirVec.y = -dirVec.y;
	}
	else if ( dir == MOVE_LEFT )
	{
		std::swap( dirVec.x, dirVec.y );
		dirVec.x = -dirVec.x;
	}
	else if ( dir == MOVE_RIGHT )
	{
		std::swap( dirVec.x, dirVec.y );
		dirVec.y = -dirVec.y;
	}
	else
	{
		return false;
	}
	// dirVec.z is 0
	glm::normalize( dirVec );
	glm::vec3 playerMins, playerMaxs;
	class_t pClass = static_cast<class_t>( self->client->ps.stats[STAT_CLASS] );
	BG_BoundingBox( pClass, &playerMins, &playerMaxs, nullptr, nullptr, nullptr );
	float width = playerMaxs.x - playerMins.x;
	float height = playerMaxs.z - playerMins.z;
	// a horizontal square with side length `width` that does not overlap with
	// the player's bbox in a diagonal direction has to have a distance of
	// at least sqrt(2) * width.
	// even though we are doing a raytrace and are not tracing the path of a square
	// area, this distance works well in experiments.
	glm::vec3 start = VEC2GLM( self->s.origin ) + dirVec * ( static_cast<float>( M_SQRT2 ) * width );
	start.z += playerMaxs.z;
	glm::vec3 end = start;
	end.z -= height * 2.f;
	trap_Trace( &trace, start, {}, {}, end, self->num(), MASK_SOLID | CONTENTS_PLAYERCLIP, 0 );
	return trace.fraction < 1.f;
}

static signed char BotGetMaxMoveSpeed( gentity_t *self )
{
	if ( usercmdButtonPressed( self->botMind->cmdBuffer.buttons, BTN_WALKING ) )
	{
		return 63;
	}

	return 127;
}

void BotStrafeDodge( gentity_t *self )
{
	usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;
	signed char speed = BotGetMaxMoveSpeed( self );
	bool floorRight = BotTraceForFloor( self, MOVE_RIGHT );
	bool floorLeft = BotTraceForFloor( self, MOVE_LEFT );

	if ( self->client->time1000 >= 500 && floorRight )
	{
		botCmdBuffer->rightmove = speed;
	}
	else if ( floorLeft )
	{
		botCmdBuffer->rightmove = -speed;
	}
	else if ( floorRight )
	{
		botCmdBuffer->rightmove = speed;
	}

	if ( ( self->client->time10000 % 2000 ) < 1000 )
	{
		if ( ( botCmdBuffer->rightmove < 0.f && floorRight ) || ( botCmdBuffer->rightmove > 0.f && floorLeft ) )
		{
			botCmdBuffer->rightmove *= -1;
		}
	}

	if ( ( self->client->time1000 % 300 ) >= 100 && ( self->client->time10000 % 3000 ) > 2000 )
	{
		botCmdBuffer->rightmove = 0;
	}
}

void BotMoveBehindPlayer( gentity_t *self, const gentity_t *humanTarget )
{
	usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;
	signed char speed = BotGetMaxMoveSpeed( self );

	// desired position: a bit behind the human, along -humanForward
	constexpr float BEHIND_DISTANCE = 100.0f;
	glm::vec3 humanPos = VEC2GLM( humanTarget->s.origin );
	glm::vec3 humanForward;
	AngleVectors( VEC2GLM( humanTarget->client->ps.viewangles ), &humanForward, nullptr, nullptr );
	glm::vec3 behindPoint = humanPos - humanForward * BEHIND_DISTANCE;

	glm::vec3 dir = behindPoint - VEC2GLM( self->s.origin );
	dir[2] = 0.0f;
	if ( glm::length2( dir ) < 1.0f )
	{
		return;
	}
	dir = glm::normalize( dir );

	glm::vec3 botForward, botRight;
	AngleVectors( VEC2GLM( self->client->ps.viewangles ), &botForward, &botRight, nullptr );

	float f = glm::dot( dir, botForward );
	float r = glm::dot( dir, botRight );

	bool floorForward = BotTraceForFloor( self, MOVE_FORWARD );
	bool floorRight   = BotTraceForFloor( self, MOVE_RIGHT );
	bool floorLeft    = BotTraceForFloor( self, MOVE_LEFT );

	if ( f > 0.1f && floorForward )
	{
		botCmdBuffer->forwardmove = speed;
	}
	else if ( f < -0.1f )
	{
		botCmdBuffer->forwardmove = -speed;
	}

	if ( r > 0.1f && floorRight )
	{
		botCmdBuffer->rightmove = speed;
	}
	else if ( r < -0.1f && floorLeft )
	{
		botCmdBuffer->rightmove = -speed;
	}

	// Keep facing the enemy while flanking behind them
	BotAimAtEnemy( self );
}

void BotMoveInDir( gentity_t *self, uint32_t dir )
{
	usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;
	signed char speed = BotGetMaxMoveSpeed( self );

	if ( dir & MOVE_FORWARD )
	{
		botCmdBuffer->forwardmove = speed;
	}
	else if ( dir & MOVE_BACKWARD )
	{
		botCmdBuffer->forwardmove = -speed;
	}

	if ( dir & MOVE_RIGHT )
	{
		botCmdBuffer->rightmove = speed;
	}
	else if ( dir & MOVE_LEFT )
	{
		botCmdBuffer->rightmove = -speed;
	}
}

void BotAlternateStrafe( gentity_t *self )
{
	usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;
	signed char speed = BotGetMaxMoveSpeed( self );
	bool floorRight = BotTraceForFloor( self, MOVE_RIGHT );
	bool floorLeft = BotTraceForFloor( self, MOVE_LEFT );

	if ( level.time % 8000 < 4000 && floorRight )
	{
		botCmdBuffer->rightmove = speed;
	}
	else if ( floorLeft )
	{
		botCmdBuffer->rightmove = -speed;
	}
	else if ( floorRight )
	{
		botCmdBuffer->rightmove = speed;
	}
}

void BotStandStill( gentity_t *self )
{
	usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;

	BotWalk( self, false );
	BotSprint( self, false );
	botCmdBuffer->forwardmove = 0;
	botCmdBuffer->rightmove = 0;
	botCmdBuffer->upmove = 0;
}

bool BotJump( gentity_t *self )
{
	if ( self->client->pers.team == TEAM_HUMANS )
	{
		int staminaJumpCost = BG_Class( self->client->ps.stats[ STAT_CLASS ] )->staminaJumpCost;

		if ( self->client->ps.stats[STAT_STAMINA] < staminaJumpCost )
		{
			return false;
		}
	}

	self->botMind->cmdBuffer.upmove = 127;
	return true;
}

bool BotSprint( gentity_t *self, bool enable )
{
	self->botMind->willSprint( enable );
	BotWalk( self, !enable );
	return enable;
}

void BotWalk( gentity_t *self, bool enable )
{
	usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;

	if ( !enable )
	{
		if ( usercmdButtonPressed( botCmdBuffer->buttons, BTN_WALKING ) )
		{
			usercmdReleaseButton( botCmdBuffer->buttons, BTN_WALKING );
			botCmdBuffer->forwardmove *= 2;
			botCmdBuffer->rightmove *= 2;
		}
		return;
	}

	if ( !usercmdButtonPressed( botCmdBuffer->buttons, BTN_WALKING ) )
	{
		usercmdPressButton( botCmdBuffer->buttons, BTN_WALKING );
		botCmdBuffer->forwardmove /= 2;
		botCmdBuffer->rightmove /= 2;
	}
}

// search for obstacle forward, and return pointer on it if any
static const gentity_t* BotGetPathBlocker( gentity_t *self, const glm::vec3 &dir,
											 const gentity_t *ignoredTarget, trace_t &trace )
{
	glm::vec3 playerMins, playerMaxs;

	if ( !( self && self->client ) )
	{
		return nullptr;
	}

	class_t pClass = static_cast<class_t>( self->client->ps.stats[STAT_CLASS] );
	BG_BoundingBox( pClass, &playerMins, &playerMaxs, nullptr, nullptr, nullptr );

	//account for how large we can step
	playerMins[2] += STEPSIZE;
	playerMaxs[2] += STEPSIZE;

	glm::vec3 origin = VEC2GLM( self->s.origin );
	glm::vec3 end = origin + BOT_OBSTACLE_AVOID_RANGE * dir;

	trap_Trace( &trace, origin, playerMins, playerMaxs, end, self->s.number, MASK_PLAYERSOLID, 0 );
	if ( ignoredTarget && trace.entityNum == ignoredTarget->s.number ) return nullptr;
	if ( ( trace.fraction < 1.0f && trace.plane.normal[ 2 ] < MIN_WALK_NORMAL ) || g_entities[ trace.entityNum ].s.eType == entityType_t::ET_BUILDABLE )
	{
		return &g_entities[trace.entityNum];
	}
	return nullptr;
}

typedef enum
{
	OBSTACLE_NONE,
	OBSTACLE_JUMPABLE,
	OBSTACLE_LADDER
} obstacle_t;

// checks if jumping would get rid of blocker
// return true if yes
//
// This currently doesn't handle jumping over map geometry, but that could be
// nice some day.
static obstacle_t BotDetectObstacle( gentity_t *self, const gentity_t *blocker,
									 const trace_t &tr1, const glm::vec3 &dir )
{
	glm::vec3 playerMins;
	glm::vec3 playerMaxs;
	float jumpMagnitude;
	trace_t tr2;

	//already normalized

	class_t pClass = static_cast<class_t>( self->client->ps.stats[STAT_CLASS] );
	BG_BoundingBox( pClass, &playerMins, &playerMaxs, nullptr, nullptr, nullptr );

	playerMins[2] += STEPSIZE;
	playerMaxs[2] += STEPSIZE;

	//Log::Debug(vtos(self->movedir));
	glm::vec3 origin = VEC2GLM( self->s.origin );
	glm::vec3 end = origin + BOT_OBSTACLE_AVOID_RANGE * dir;

	// Reuse the blocker sweep from BotGetPathBlocker.
	if ( tr1.fraction >= 1.0f || blocker != &g_entities[tr1.entityNum] )
	{
		return OBSTACLE_NONE;
	}

	jumpMagnitude = BG_Class( ( class_t )self->client->ps.stats[STAT_CLASS] )->jumpMagnitude;

	//find the actual height of our jump
	jumpMagnitude = Square( jumpMagnitude ) / ( self->client->ps.gravity * 2 );

	//prepare for trace
	playerMins[2] += jumpMagnitude;
	playerMaxs[2] += jumpMagnitude;

	//check if jumping will clear us of entity
	trap_Trace( &tr2, origin, playerMins, playerMaxs, end, self->s.number, MASK_PLAYERSOLID, 0 );

	classAttributes_t const* pcl = BG_Class( pClass );
	bool canUseLadder = pcl->abilities & SCA_CANUSELADDERS;
	bool canWallwalk = pcl->abilities & SCA_WALLCLIMBER;
	bool ladder = ( canUseLadder || canWallwalk )
		&& ( ( tr1.entityNum == ENTITYNUM_WORLD && tr1.surfaceFlags & SURF_LADDER )
		|| ( tr2.entityNum == ENTITYNUM_WORLD && tr2.surfaceFlags & SURF_LADDER ) )
		;

	if ( ladder )
	{
		return OBSTACLE_LADDER;
	}

	if ( blocker->s.eType == entityType_t::ET_BUILDABLE
			&& blocker->s.modelindex == BA_A_BARRICADE
			&& G_OnSameTeam( self, blocker ) )
	{
		glm::vec3 mins, maxs;
		BG_BoundingBox( static_cast<buildable_t>( blocker->s.modelindex ), &mins, &maxs );
		maxs.z *= BARRICADE_SHRINKPROP;
		glm::vec3 pos = VEC2GLM( blocker->s.origin );
		BG_BoundingBox( pClass, &playerMins, &playerMaxs, nullptr, nullptr, nullptr );
		if ( origin.z + playerMins.z >= pos.z + maxs.z )
		{
			return OBSTACLE_JUMPABLE;
		}
	}

	//if we can jump over it, then jump
	return tr2.fraction == 1.0f ? OBSTACLE_JUMPABLE : OBSTACLE_NONE;
}

// Determine a new direction, which may be unchanged (forward) or sideway. It
// does try the following every second: one time left, one time right and one
// time forward until they find their way.
static void BotFindDefaultSteerTarget( gentity_t *self, glm::vec3 &dir )
{
	// turn this into a 2D problem
	dir[2] = 0;
	// a vector 90° from dir, pointing right and of same magnitude
	glm::vec3 right = glm::vec3(dir[1], -dir[0], 0);

	// We add a delta determined from clientNum to avoid bots
	// dancing in sync
	int time = (110 * self->num() + self->client->time10000) % 1600;

	bool invert = time < 800;
	// part of the time we go straight instead
	// 600 instead of 800 because we want some left/right
	// asymetry in case it helps
	bool sideways = std::abs(time - 600) < 500;

	if ( sideways )
	{
		// 2*right + 1*dir means an angle of atan(2/1) = 63°. This
		// seems about right
		dir += right * (invert ? -1.0f : 1.0f)
			     * 2.0f;
	}
}

static bool BotLocalDirectionClear( gentity_t *self, const glm::vec3 &direction )
{
	glm::vec3 mins, maxs;
	BG_BoundingBox( static_cast<class_t>( self->client->ps.stats[ STAT_CLASS ] ),
	                &mins, &maxs, nullptr, nullptr, nullptr );
	mins.z += STEPSIZE;
	maxs.z += STEPSIZE;
	glm::vec3 start = VEC2GLM( self->s.origin );
	trace_t trace;
	trap_Trace( &trace, start, mins, maxs, start + BOT_OBSTACLE_AVOID_RANGE * direction,
	            self->s.number, MASK_PLAYERSOLID, 0 );
	return !trace.startsolid && trace.fraction >= 1.0f;
}

// Try to find a path around the obstacle by projecting 5
// traces in 15° steps in both directions.
// Return true if a path could be found.
// This function will always set "dir", even if it fails.
static bool BotFindSteerTarget( gentity_t *self, glm::vec3 &dir )
{
	glm::vec3 forward;
	glm::vec3 testPoint1, testPoint2;
	glm::vec3 playerMins, playerMaxs;
	float yaw1, yaw2;
	trace_t trace1, trace2;
	int i;
	glm::vec3 angles;

	if ( !( self && self->client ) )
	{
		return false;
	}

	//get bbox
	class_t pclass = static_cast<class_t>( self->client->ps.stats[STAT_CLASS] );
	BG_BoundingBox( pclass, &playerMins, &playerMaxs, nullptr, nullptr, nullptr );

	//account for stepsize
	playerMins[2] += STEPSIZE;
	playerMaxs[2] += STEPSIZE;

	//get the yaw (left/right) we dont care about up/down
	angles = vectoangles( dir );
	yaw1 = yaw2 = angles[ YAW ];

	//directly infront of us is blocked, so dont test it
	yaw1 -= 15;
	yaw2 += 15;

	//forward vector is 2D
	forward[ 2 ] = 0;

	//find an unobstructed position
	//we check the full 180 degrees in front of us
	glm::vec3 origin = VEC2GLM( self->s.origin );
	for ( i = 0; i < 5; i++, yaw1 -= 15 , yaw2 += 15 )
	{
		//compute forward for right
		forward[0] = cosf( DEG2RAD( yaw1 ) );
		forward[1] = sinf( DEG2RAD( yaw1 ) );
		//forward is already normalized
		//try the right
		testPoint1 = origin + BOT_OBSTACLE_AVOID_RANGE * forward;

		//test it
		trap_Trace( &trace1, origin, playerMins, playerMaxs, testPoint1, self->s.number,
		            MASK_PLAYERSOLID, 0 );

		//check if unobstructed
		if ( trace1.fraction >= 1.0f )
		{
			dir = forward;
			return true;
		}

		//compute forward for left
		forward[0] = cosf( DEG2RAD( yaw2 ) );
		forward[1] = sinf( DEG2RAD( yaw2 ) );
		//forward is already normalized
		//try the left
		testPoint2 = origin + BOT_OBSTACLE_AVOID_RANGE * forward;

		//test it
		trap_Trace( &trace2, origin, playerMins, playerMaxs, testPoint2, self->s.number,
		            MASK_PLAYERSOLID, 0 );

		//check if unobstructed
		if ( trace2.fraction >= 1.0f )
		{
			dir = forward;
			return true;
		}
	}

	// We couldnt find a "smart" new position, try a validated fallback.
	BotFindDefaultSteerTarget( self, dir );
	return BotLocalDirectionClear( self, dir );
}

// This function tries to detect obstacles and to find a way
// around them. It always sets dir as the output value.
// Returns true on error
static bool BotAvoidObstacles( gentity_t *self, glm::vec3 &dir, bool ignoreGeometry,
								   obstacle_t &obst, const gentity_t *ignoredTarget = nullptr,
								   const gentity_t **blockerOut = nullptr )
{
	dir = self->botMind->nav().dir;
	trace_t blockerTrace;
	gentity_t const *blocker = BotGetPathBlocker( self, dir, ignoredTarget, blockerTrace );
	if ( blockerOut ) *blockerOut = blocker;

	if ( !blocker )
	{
		return false;
	}

	// check for crouching
	if ( G_Team( self ) == TEAM_HUMANS && g_bot_autocrouch.Get() )
	{
		glm::vec3 playerMins;
		glm::vec3 playerCMaxs;
		trace_t trace;

		class_t pClass = static_cast<class_t>( self->client->ps.stats[STAT_CLASS] );
		BG_BoundingBox( pClass, &playerMins, nullptr, &playerCMaxs, nullptr, nullptr );

		glm::vec3 origin = VEC2GLM( self->s.origin );
		glm::vec3 end = origin + BOT_OBSTACLE_AVOID_RANGE * dir;

		//make sure we are moving into a block
		trap_Trace( &trace, origin, playerMins, playerCMaxs, end, self->s.number, MASK_PLAYERSOLID, 0 );
		if ( trace.fraction >= 1.0f )
		{
			self->botMind->cmdBuffer.upmove = -127;
			return false;
		}
	}

	// Teammate traffic is handled before the generic jump classifier so bots
	// do not jump over one another.
	if ( blocker->s.eType == entityType_t::ET_PLAYER && blocker->client
	  && blocker->client->pers.isBot && G_OnSameTeam( self, blocker ) )
	{
		glm::vec2 intended( dir.x, dir.y );
		glm::vec2 velocity( blocker->client->ps.velocity[0], blocker->client->ps.velocity[1] );
		float speed = glm::length( velocity );
		float alignment = speed >= BOT_TEAMMATE_MIN_SPEED && glm::length2( intended ) > 0.01f
			? glm::dot( glm::normalize( velocity ), glm::normalize( intended ) ) : 0.0f;
		if ( alignment >= 0.5f )
		{
			glm::vec3 reverse = -dir;
			if ( BotLocalDirectionClear( self, reverse ) )
			{
				BotWalk( self, true );
				dir = reverse;
				return false;
			}
			return true;
		}
		if ( alignment <= -0.5f )
		{
			glm::vec3 right( dir.y, -dir.x, 0.0f );
			if ( BotLocalDirectionClear( self, right ) )
			{
				dir = right;
				return false;
			}
		}
		// Stationary, crossing, or blocked-right traffic uses tested detours.
		if ( BotFindSteerTarget( self, dir ) ) return false;
		return true;
	}

	obst = BotDetectObstacle( self, blocker, blockerTrace, dir );
	if ( obst == OBSTACLE_JUMPABLE && BotJump( self ) )
	{
		return false;
	}
	else if ( obst == OBSTACLE_LADDER )
	{
		// Look up to climb the ladder. Wall-climbing aliens use upmove to
		// engage their wall-walk controller when they contact the ladder.
		if ( BG_ClassHasAbility( self->client->ps.stats[ STAT_CLASS ], SCA_WALLCLIMBER ) )
		{
			self->botMind->cmdBuffer.upmove = -127;
		}
		dir.z += 200.f;
		return false;
	}

	if ( BotFindSteerTarget( self, dir ) )
	{
		return false;
	}

	// ignore some stuff like geometry, movers...
	switch( blocker->s.eType )
	{
		case entityType_t::ET_GENERAL:
		case entityType_t::ET_MOVER:
			if ( ignoreGeometry )
			{
				return false;
			}
		default:
			break;
	}

	return true;
}

// `dir` does not need to be normalized
static void BotDirectionToUsercmd( gentity_t *self, const glm::vec3 &dir, usercmd_t *cmd )
{
	if ( glm::length2( glm::vec2(dir) ) < 1.0e-5f )
	{
		cmd->forwardmove = 0;
		cmd->rightmove = 0;
		return;
	}

	glm::vec3 forward;
	glm::vec3 right;

	float forwardmove;
	float rightmove;
	signed char speed = BotGetMaxMoveSpeed( self );

	AngleVectors( VEC2GLM( self->client->ps.viewangles ), &forward, &right, nullptr );

	// get direction and non-optimal magnitude
	forwardmove = speed * Alignment2D( forward, dir ); // Alignment2D is cos() so we have forwardmove²+rightmove² = 1
	rightmove = speed * Alignment2D( right, dir );

	// find optimal magnitude to make speed as high as possible
	if ( fabsf( forwardmove ) > fabsf( rightmove ) )
	{
		float highestforward = forwardmove < 0 ? -speed : speed;

		float highestright = highestforward * rightmove / forwardmove;

		cmd->forwardmove = ClampChar( highestforward );
		cmd->rightmove = ClampChar( highestright );
	}
	else
	{
		float highestright = rightmove < 0 ? -speed : speed;

		float highestforward = highestright * forwardmove / rightmove;

		cmd->forwardmove = ClampChar( highestforward );
		cmd->rightmove = ClampChar( highestright );
	}
}

// Makes bot aim more or less slowly in a direction
bool BotFightMoveToGoal( gentity_t *self, const gentity_t *target )
{
	glm::vec3 dir;
	obstacle_t obstacle = OBSTACLE_NONE;
	const gentity_t *blocker = nullptr;
	if ( BotAvoidObstacles( self, dir, false, obstacle, target, &blocker ) )
	{
		self->botMind->cmdBuffer.forwardmove = 0;
		self->botMind->cmdBuffer.rightmove = 0;
		return false;
	}
	if ( blocker && blocker->s.eType == entityType_t::ET_BUILDABLE
	  && level.time - self->botMind->stuckTime >= 1700 )
	{
		BotReportBlockedApproach( self->num() );
	}
	BotDirectionToUsercmd( self, dir, &self->botMind->cmdBuffer );
	return true;
}

static void BotSeek( gentity_t *self, const glm::vec3 &direction )
{
	glm::vec3 viewOrigin = BG_GetClientViewOrigin( &self->client->ps );

	// move directly toward the target
	BotDirectionToUsercmd( self, direction, &self->botMind->cmdBuffer );

	glm::vec3 seekPos = viewOrigin + 100.f * direction;

	// slowly change our aim to point to the target
	BotSlowAim( self, seekPos, 0.6 );
	BotAimAtLocation( self, seekPos );
}

bool BotTryStuckRecovery( gentity_t *self )
{
	constexpr int softStuckThreshold = 5000;
	if ( level.time - self->botMind->stuckTime <= softStuckThreshold )
	{
		return false;
	}

	glm::vec3 recoveryDirection;
	if ( !BotFindStuckRecoveryDirection( self, recoveryDirection ) )
	{
		return false;
	}

	BotJump( self );
	BotSeek( self, recoveryDirection );
	return true;
}

/*
=========================
Global Bot Navigation
=========================
*/

static Cvar::Cvar<int> g_bot_upwardNavconMinHeight("g_bot_upwardNavconMinHeight", "minimal height difference for bots to use special upward movement.", Cvar::NONE, 100);
static Cvar::Cvar<int> g_bot_upwardLeapAngleCorr("g_bot_upwardLeapAngleCorr", "is added to the angle for mantis and dragoon when leaping upward (in degrees).", Cvar::NONE, 20);

static int WallclimbStopTime( gentity_t *self )
{
	// experiments suggest an appropriate value of 4 milliseconds per distance
	// unit, add 500 milliseconds as safety margin
	// if the bot is moving downwards from the navcon start, lastNavconDistance
	// will be negative
	// TODO: take the different speeds of the classes into account
	return self->botMind->lastNavconTime + self->botMind->lastNavconDistance * 4 + 500;
}

// check if a wall climbing bot is running into an attackable human entity, if so: attack it
static void BotMaybeAttackWhileClimbing( gentity_t *self )
{
	int ownClass = self->client->ps.stats[ STAT_CLASS ];
	glm::vec3 playerMins, playerMaxs;
	BG_BoundingBox( static_cast<class_t>( ownClass ), &playerMins, &playerMaxs, nullptr, nullptr, nullptr );

	glm::vec3 origin = VEC2GLM( self->s.origin );
	glm::vec3 forward;
	AngleVectors( VEC2GLM( self->client->ps.viewangles ), &forward, nullptr, nullptr );
	auto range = ownClass == PCL_ALIEN_LEVEL0 ? LEVEL0_BITE_RANGE : LEVEL1_CLAW_RANGE;

	trace_t trace;
	glm::vec3 end = origin + range * forward;
	trap_Trace( &trace, origin, playerMins, playerMaxs, end, self->s.number, MASK_PLAYERSOLID, 0 );

	if ( trace.fraction < 1.0f )
	{
		gentity_t const* hit = &g_entities[ trace.entityNum ];
		bool hitEnemy = not ( G_OnSameTeam( self, hit ) || G_Team( hit ) == TEAM_NONE );

		if ( hitEnemy )
		{
			int distanceExtension = 30;  // roughly corresponds to 100 milliseconds
			// upper bound for extensions, in case a bot loops on a wall:
			int extendedDistance = std::max( self->botMind->lastNavconDistance + distanceExtension, 4000 );

			if ( ownClass == PCL_ALIEN_LEVEL0 && G_DretchCanDamageEntity( hit ) )
			{
				self->botMind->lastNavconDistance = extendedDistance;
			}
			else if ( ownClass == PCL_ALIEN_LEVEL1 )
			{
				usercmd_t *botCmdBuffer = &self->botMind->cmdBuffer;
				BotFireWeapon( WPM_PRIMARY, botCmdBuffer );
				self->botMind->lastNavconDistance = extendedDistance;
			}
		}
	}
}

// could use BG_ClassHasAbility( pcl, SCA_WALLCLIMBER ) to check if calling
// this is a good idea
static void BotClimbToGoal( gentity_t *self )
{
	glm::vec3 ownPos = VEC2GLM( self->s.origin );
	glm::vec3 dir = self->botMind->nav().dir;
	BotAimAtLocation( self, ownPos + 100.f * dir );
	self->botMind->cmdBuffer.upmove = -127;
	self->botMind->cmdBuffer.forwardmove = 127;
	self->botMind->cmdBuffer.rightmove = 0;
	BotMaybeAttackWhileClimbing( self );
}

void BotMoveUpward( gentity_t *self, glm::vec3 nextCorner )
{
	const playerState_t& ps  = self->client->ps;
	weaponMode_t wpm = WPM_NONE;
	int magnitude = 0;
	switch ( ps.stats [ STAT_CLASS ] )
	{
	case PCL_ALIEN_BUILDER0_UPG:
	case PCL_ALIEN_LEVEL0:
		BotClimbToGoal( self );
		break;
	case PCL_ALIEN_LEVEL1:
		if ( level.time < WallclimbStopTime( self ) )
		{
			BotClimbToGoal( self );
			return;
		}
		if ( ps.weaponCharge <= 50 ) // I don't remember why 50
		{
			wpm = WPM_SECONDARY;
			magnitude = LEVEL1_POUNCE_DISTANCE;
		}
		break;
	case PCL_ALIEN_LEVEL2:
	case PCL_ALIEN_LEVEL2_UPG:
		{
			self->botMind->cmdBuffer.forwardmove = 127;
			self->botMind->cmdBuffer.rightmove = 0;
			self->botMind->cmdBuffer.angles[ PITCH ] = ANGLE2SHORT( -60.f ) - self->client->ps.delta_angles[ PITCH ];
			BotJump( self );
			break;
		}
	case PCL_ALIEN_LEVEL3:
		if ( ps.weaponCharge < LEVEL3_POUNCE_TIME )
		{
			wpm = WPM_SECONDARY;
			magnitude = LEVEL3_POUNCE_JUMP_MAG;
		}
		break;
	case PCL_ALIEN_LEVEL3_UPG:
		if ( ps.weaponCharge < LEVEL3_POUNCE_TIME_UPG )
		{
			wpm = WPM_SECONDARY;
			magnitude = LEVEL3_POUNCE_JUMP_MAG_UPG;
		}
		break;
	default:
		return;
	}
	if ( wpm != WPM_NONE )
	{
		usercmd_t &botCmdBuffer = self->botMind->cmdBuffer;

		float pitch = Math::Clamp(
			-CalcAimPitch( self, nextCorner, magnitude ) - g_bot_upwardLeapAngleCorr.Get(),
			-90.f, 90.f );
		self->botMind->cmdBuffer.angles[ PITCH ] =
			ANGLE2SHORT( pitch ) - self->client->ps.delta_angles[ PITCH ];

		BotFireWeapon( wpm, &botCmdBuffer );
	}
}

static Cvar::Cvar<float>  g_bot_jetpackLandingZ("g_bot_jetpackLandingZ", "how far below the desired height the landing manouver is initiated", Cvar::NONE, 100);
static Cvar::Cvar<float>  g_bot_jetpackOvershootZ("g_bot_jetpackOvershootZ", "how far above the desired height the jetpack is stopped", Cvar::NONE, 0);

static bool BotFlyUpward( gentity_t *self, glm::vec3 &ownPos, glm::vec3 &nextCorner )
{
	switch ( self->botMind->jetpackState )
	{
	case BOT_JETPACK_NONE:
		if ( level.time - self->botMind->lastNavconTime < 500 && self->botMind->lastNavconDistance > 50 )
		{
			self->botMind->jetpackState = BOT_JETPACK_NAVCON_WAITING;
			return true;
		}
		return false;
	case BOT_JETPACK_NAVCON_WAITING:
		{
			// firing a full fuel tank will reach a relative height of about 1500 quake units
			// use a little less here for safety
			float maxDistance = 1200.f;
			float actualDistance = static_cast<float>( self->botMind->lastNavconDistance );
			float maxFuel = static_cast<float>( JETPACK_FUEL_MAX );
			int requiredFuel = static_cast<int>( maxFuel * actualDistance / maxDistance );
			if ( self->client->ps.stats[ STAT_FUEL ] >= requiredFuel && level.time - self->botMind->lastNavconTime > 500 )
			{
				self->botMind->jetpackState = BOT_JETPACK_NAVCON_FLYING;
			}
		}
		BotResetStuckTime( self );
		BotStandStill( self );
		return true;
	case BOT_JETPACK_NAVCON_FLYING:
		if ( nextCorner.z < ownPos.z + g_bot_jetpackLandingZ.Get() )
		{
			self->botMind->jetpackState = BOT_JETPACK_NAVCON_LANDING;
		}
		BotStandStill( self );
		self->botMind->cmdBuffer.upmove = 127;
		return true;
	case BOT_JETPACK_NAVCON_LANDING:
		if ( nextCorner.z + g_bot_jetpackOvershootZ.Get() < ownPos.z )
		{
			self->botMind->jetpackState = BOT_JETPACK_NONE;
			return false;
		}
		self->botMind->cmdBuffer.upmove = 127;
		return true;
	default:
		return false;
	}
}

static bool BotTryMoveUpward( gentity_t *self )
{
	int selfClientNum = self->client->num();
	glm::vec3 ownPos = VEC2GLM( self->s.origin );
	glm::vec3 nextCorner;
	bool hasNextCorner = G_BotPathNextCorner( selfClientNum, nextCorner );

	if ( !hasNextCorner )
	{
		nextCorner = self->botMind->nav().tpos;
	}

	// if not trying to move upward
	if ( nextCorner.z - ownPos.z < g_bot_upwardNavconMinHeight.Get() )
	{
		switch ( self->client->ps.stats [ STAT_CLASS ] )
		{
		case PCL_HUMAN_NAKED:
		case PCL_HUMAN_LIGHT:
		case PCL_HUMAN_MEDIUM:
			// might have a jetpack, that case is handled below
			break;
		case PCL_ALIEN_BUILDER0_UPG:
		case PCL_ALIEN_LEVEL0:
		case PCL_ALIEN_LEVEL1:
			if ( level.time > WallclimbStopTime( self ) )
			{
				return false;
			}
			break;
		default:
			return false;
		}
	}

	int diff = level.time - self->botMind->lastNavconTime;
	int limit = LEVEL3_POUNCE_TIME_UPG * 3 / 2;  // seems to be reasonable for all classes
	switch ( self->client->ps.stats [ STAT_CLASS ] )
	{
	case PCL_HUMAN_NAKED:
	case PCL_HUMAN_LIGHT:
	case PCL_HUMAN_MEDIUM:
		if ( !BG_InventoryContainsUpgrade( UP_JETPACK, self->client->ps.stats ) )
		{
			return false;
		}
		return BotFlyUpward( self, ownPos, nextCorner );
	case PCL_ALIEN_LEVEL0:
	case PCL_ALIEN_LEVEL1:
	case PCL_ALIEN_LEVEL2:
	case PCL_ALIEN_LEVEL2_UPG:
		if ( level.time > WallclimbStopTime( self ) )
		{
			return false;
		}
		break;
	case PCL_ALIEN_LEVEL3:
	case PCL_ALIEN_LEVEL3_UPG:
		if ( diff < 0 || diff > limit )
		{
			return false;
		}
		BotStandStill( self );
		break;
	case PCL_ALIEN_LEVELFLY:
		return false;
	default:
		break;
	}

	BotMoveUpward( self, nextCorner );
	return true;
}

// This function makes the bot move and aim at it's goal, trying
// to move faster if the skill is high enough, depending on it's
// class.
// Returns false on failure.
bool BotMoveToGoal( gentity_t *self )
{
	glm::vec3 dir;
	constexpr int ignoreGeometryThreshold = 1700; // 1.7s, we seem stuck
	constexpr int softStuckThreshold = 5000; // 5s, something's fishy
	int stuckTime = level.time - self->botMind->stuckTime;
	class_t currentClass = static_cast<class_t>( self->client->ps.stats[ STAT_CLASS ] );

	if ( stuckTime > ignoreGeometryThreshold
	  && ( currentClass == PCL_ALIEN_LEVEL3_UPG || currentClass == PCL_ALIEN_LEVEL4 ) )
	{
		// The obstacle classifier can fail to recognize a jumpable lip or
		// prop. Give large jump-capable aliens a recovery jump before they
		// are considered permanently stuck.
		BotJump( self );
	}

	if ( stuckTime > softStuckThreshold )
	{
		if ( BotTryStuckRecovery( self ) )
		{
			return true;
		}

		if ( BotDevolveIfNavigationBlocked( self, stuckTime ) )
		{
			return true;
		}

		// No displacement for long enough means this objective is not
		// currently actionable. Returning failure lets the behavior tree
		// select another objective instead of steering forever. Restart the
		// stuck timer as well, so the replacement objective gets time to move
		// the bot before it too is rejected as stuck.
		TraceBotMoveFailure( self, "stuck timeout" );
		BotResetStuckTime( self );
		return false;
	}

	// At start, ignore geometry, unless we seem stuck for too long.
	// This avoids the following two bugs:
	//
	//  * https://github.com/Unvanquished/Unvanquished/issues/2358
	//    Maybe this issue would be better avoided by treating open door
	//    panes as obstacle, but in the current state this would make bot
	//    "loose focus" because their path was deemed invalid.
	//
	//  * https://github.com/Unvanquished/Unvanquished/issues/2263
	//    Maybe this issue would be better avoided by building thighter
	//    navmesh, so that the corners would be less susceptible to be
	//    blocking. A quick try didn't seem to show that other solution to
	//    be satisfying.

	bool ignoreGeometry = stuckTime < ignoreGeometryThreshold;
	obstacle_t obstacle = OBSTACLE_NONE;
	const gentity_t *blocker = nullptr;
	bool avoidanceFailed = BotAvoidObstacles( self, dir, ignoreGeometry, obstacle, nullptr, &blocker );
	if ( blocker && blocker->s.eType == entityType_t::ET_BUILDABLE && stuckTime >= ignoreGeometryThreshold )
	{
		BotReportBlockedApproach( self->num() );
	}
	if ( avoidanceFailed )
	{
		if ( BotTryMoveUpward( self ) )
		{
			return true;
		}

		self->botMind->cmdBuffer.forwardmove = 0;
		self->botMind->cmdBuffer.rightmove = 0;
		// if we have not moved much for some time, let's propagate
		// a failure status, so we can find another goal
		TraceBotMoveFailure( self, "obstacle avoidance" );
		return false;
	}

	BotSeek( self, dir );

	team_t targetTeam = TEAM_NONE;
	if ( self->botMind->goal.targetsValidEntity() )
	{
		targetTeam = G_Team( self->botMind->goal.getTargetedEntity() );
	}

	// if target is friendly, let's go there quickly (heal, poison) by using trick moves
	// when available (still need to implement wall walking, but that will be more complex)
	if ( G_Team( self ) == TEAM_ALIENS && G_Team( self ) != targetTeam )
	{
		BotTryMoveUpward( self );
		return true;
	}
	else if ( BotTryMoveUpward( self ) )
	{
		return true;
	}

	weaponMode_t wpm = WPM_NONE;
	int magnitude = 0;
	const playerState_t& ps  = self->client->ps;
	if ( ( G_Team( self ) == TEAM_HUMANS && !self->botMind->skillSet[BOT_H_FAST_FLEE] )
			|| ( G_Team( self ) == TEAM_ALIENS && !self->botMind->skillSet[BOT_A_FAST_FLEE] ) )
	{
		if ( G_Team( self ) == TEAM_HUMANS )
		{
			BotWalkIfStaminaLow( self );
		}
		return true;
	}
	switch ( ps.stats [ STAT_CLASS ] )
	{
		case PCL_HUMAN_NAKED:
		case PCL_HUMAN_LIGHT:
		case PCL_HUMAN_MEDIUM:
		case PCL_HUMAN_BSUIT:
			BotSprint( self, true );
			BotWalkIfStaminaLow( self );
			break;
		//those classes do not really have capabilities allowing them to be
		//significantly faster while fleeing (except jumps, but that also
		//makes them easier to hit I'd say)
		case PCL_ALIEN_BUILDER0:
		case PCL_ALIEN_BUILDER0_UPG:
		case PCL_ALIEN_LEVEL0:
			break;
		case PCL_ALIEN_LEVEL1:
			if ( ps.weaponCharge <= 50 ) // I don't remember why 50
			{
				wpm = WPM_SECONDARY;
				magnitude = LEVEL1_POUNCE_DISTANCE;
			}
			break;
		case PCL_ALIEN_LEVEL2:
		case PCL_ALIEN_LEVEL2_UPG:
		{
			// make marauder jump randomly to be harder to hit
			// don't do this on every frame though, we would loose
			// a lot of maneuverability
			int msec = level.time - level.previousTime;
			constexpr float jumpChance = 0.2f; // chance per second
			if ( (jumpChance / 1000.0f) * msec > BG_random() )
			{
				BotJump( self );
			}
			break;
		}
		case PCL_ALIEN_LEVEL3:
			// flee by repeatedly charging and releasing the pounce
			// however, charging the pounce prevents jumping
			// if we are facing an obstacle we can jump over:
			// stop charging (or do not start charging) until we have
			// jumped over the obstacle
			if ( ps.weaponCharge < LEVEL3_POUNCE_TIME
				 && obstacle != OBSTACLE_JUMPABLE )
			{
				wpm = WPM_SECONDARY;
				magnitude = LEVEL3_POUNCE_JUMP_MAG;
			}
		break;
		case PCL_ALIEN_LEVEL3_UPG:
			// see the comment at case PCL_ALIEN_LEVEL3
			if ( ps.weaponCharge < LEVEL3_POUNCE_TIME_UPG
				 && obstacle != OBSTACLE_JUMPABLE )
			{
				wpm = WPM_SECONDARY;
				magnitude = LEVEL3_POUNCE_JUMP_MAG_UPG;
			}
			break;
		case PCL_ALIEN_LEVEL4:
			wpm = WPM_SECONDARY;
		break;
	}
	if ( wpm != WPM_NONE )
	{
		usercmd_t &botCmdBuffer = self->botMind->cmdBuffer;
		if ( magnitude )
		{
			glm::vec3 target = self->botMind->nav().tpos;
			float pitch = -CalcAimPitch( self, target, magnitude ) / 3;
			self->botMind->cmdBuffer.angles[ PITCH ] =
				ANGLE2SHORT( pitch ) - self->client->ps.delta_angles[ PITCH ];
		}
		BotFireWeapon( wpm, &botCmdBuffer );
	}
	return true;
}

bool FindRouteToTarget( gentity_t *self, botTarget_t target, bool allowPartial )
{
	botRouteTarget_t routeTarget;
	BotTargetToRouteTarget( self, target, &routeTarget );
	return G_BotFindRoute( self->s.number, &routeTarget, allowPartial );
}
