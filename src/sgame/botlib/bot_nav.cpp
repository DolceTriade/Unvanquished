/*
===========================================================================

Daemon BSD Source Code
Copyright (c) 2013 Daemon Developers
All rights reserved.

This file is part of the Daemon BSD Source Code (Daemon Source Code).

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the Daemon developers nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL DAEMON DEVELOPERS BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS

===========================================================================
*/

#include "common/Common.h"
#include "bot_local.h"
#include "bot_api.h"
#include "sgame/sg_local.h"

#include <algorithm>

Bot_t agents[ MAX_CLIENTS ];

/*
====================
bot_nav.cpp

All vectors used as inputs and outputs to functions here use the engine's coordinate system
====================
*/

#if 0
static void BotSetPolyFlags(
	const glm::vec3 &origin, const glm::vec3 &mins, const glm::vec3 &maxs, unsigned short flags )
{
	if ( !numNavData )
	{
		return;
	}

	// convert possibly lopsided extents to centered ones
	glm::vec3 qCenter = origin + 0.5f * ( mins + maxs );
	glm::vec3 qExtents = 0.5f * ( maxs - mins );

	// convert to recast coordinates
	rVec center(qCenter);
	rVec extents(qExtents);

	// setup a filter so our queries include disabled polygons
	// FIXME: that doesn't make sense! POLYFLAGS_DISABLED is 0
	dtQueryFilter filter;
	filter.setIncludeFlags( POLYFLAGS_WALK | POLYFLAGS_DISABLED );
	filter.setExcludeFlags( 0 );

	for ( int i = 0; i < numNavData; i++ )
	{
		const int maxPolys = 20;
		int polyCount = 0;
		dtPolyRef polys[ maxPolys ];

		dtNavMeshQuery *query = BotNavData[ i ].query;
		dtNavMesh *mesh = BotNavData[ i ].mesh;

		query->queryPolygons( center, extents, &filter, polys, &polyCount, maxPolys );

		for ( int j = 0; j < polyCount; j++ )
		{
			mesh->setPolyFlags( polys[ j ], flags );
		}
	}
}
#endif

// must be called on class or upgrade change
// sets navmesh and polyflag filter
void G_BotSetNavMesh( gentity_t *ent )
{
	class_t newClass = NavmeshForClass( static_cast<class_t>( ent->client->ps.stats[ STAT_CLASS ] ),
	                                    g_bot_navmeshReduceTypes.Get() );

	NavData_t *nav = nullptr;

	for ( int i = 0; i < numNavData; i++ )
	{
		if ( BotNavData[ i ].species == newClass )
		{
			nav = &BotNavData[ i ];
			break;
		}
	}

	Bot_t &bot = agents[ ent->num() ];

	if ( !nav )
	{
		Log::Warn( "G_BotSetNavMesh: no navmesh for %s", BG_Class( newClass )->name );

		if ( bot.nav == nullptr )
		{
			// Drop to prevent the imminent crash
			Sys::Drop( "bot spawned as %s without a navmesh", BG_Class( newClass )->name );
		}

		return;
	}

	// should only init the corridor once
	if ( !bot.corridor.getPath() )
	{
		if ( !bot.corridor.init( MAX_BOT_PATH ) )
		{
			Sys::Drop( "Out of memory (bot corridor init)" );
		}
	}

	int polyflags = POLYFLAGS_WALK;
	if ( BG_InventoryContainsUpgrade( UP_JETPACK, ent->client->ps.stats ) )
	{
		polyflags |= POLYFLAGS_JETPACK;
	}
	bot.filter.setIncludeFlags( polyflags );
	bot.filter.setExcludeFlags( 0 );

	bot.nav = nav;
	float clearVec[3]{};
	bot.corridor.reset( 0, clearVec );
	bot.clientNum = ent->num();
	bot.needReplan = true;
	bot.trafficReplanTime = 0;
	bot.failedApproachPolys.fill( 0 );
	bot.failedApproachUntil = 0;
	bot.offMesh = false;
	bot.failedNavconUntil = 0;
	bot.failedNavconPoly = 0;
	bot.numCorners = 0;
	memset( bot.routeResults, 0, sizeof( bot.routeResults ) );
}

void BotReportBlockedApproach( int botClientNum )
{
	if ( botClientNum < 0 || botClientNum >= MAX_CLIENTS ) return;
	Bot_t &bot = agents[ botClientNum ];
	if ( level.time < bot.failedApproachUntil ) return;
	const dtPolyRef *path = bot.corridor.getPath();
	const int pathCount = bot.corridor.getPathCount();
	if ( !bot.nav || !path || pathCount < 2 ) return;

	bot.failedApproachPolys.fill( 0 );
	const int count = std::min( static_cast<int>( bot.failedApproachPolys.size() ), pathCount - 1 );
	for ( int i = 0; i < count; ++i ) bot.failedApproachPolys[i] = path[i + 1];
	bot.failedApproachUntil = level.time + 4000;
	bot.needReplan = true;
	bot.trafficReplanTime = 0;
}

static void GetEntPosition( int num, rVec &pos )
{
	pos = rVec( VEC2GLM( g_entities[ num ].s.origin ) );
}

bool G_BotFindRoute( int botClientNum, const botRouteTarget_t *target, bool allowPartial )
{
	rVec start;
	Bot_t *bot = &agents[ botClientNum ];

	GetEntPosition( botClientNum, start );
	return FindRoute( bot, start, *target, allowPartial );
}

bool G_BotProjectPoint( int botClientNum, const glm::vec3 &position,
                       const glm::vec3 &extents, botNavPoint_t &point )
{
	Bot_t *bot = &agents[ botClientNum ];
	if ( !bot->nav )
	{
		return false;
	}

	dtPolyRef ref = 0;
	rVec projected;
	dtStatus status = bot->nav->query->findNearestPoly(
		rVec( position ), rVec( extents ), &bot->filter, &ref, projected );
	if ( dtStatusFailed( status ) || !ref )
	{
		return false;
	}

	point.position = projected.ToQuake();
	point.polygon = ref;
	return true;
}

int G_BotFindRouteToPoints( int botClientNum, const botNavPoint_t *points, int count )
{
	Bot_t *bot = &agents[ botClientNum ];
	if ( !bot->nav || !points || count <= 0 )
	{
		return -1;
	}

	rVec origin, start;
	dtPolyRef startRef;
	GetEntPosition( botClientNum, origin );
	if ( !BotFindNearestPoly( bot, origin, &startRef, start ) )
	{
		return -1;
	}

	for ( int i = 0; i < count; ++i )
	{
		dtPolyRef endRef = static_cast<dtPolyRef>( points[ i ].polygon );
		if ( !bot->nav->query->isValidPolyRef( endRef, &bot->filter ) )
		{
			continue;
		}

		rVec end( points[ i ].position );
		dtPolyRef path[ MAX_BOT_PATH ];
		int pathCount = 0;
		dtStatus status = BotFindPathWithTraffic(
			bot, startRef, endRef, start, end, path, &pathCount, MAX_BOT_PATH );
		if ( dtStatusFailed( status ) || dtStatusDetail( status, DT_PARTIAL_RESULT )
		  || dtStatusDetail( status, DT_BUFFER_TOO_SMALL ) || !pathCount
		  || path[ pathCount - 1 ] != endRef )
		{
			continue;
		}

		bot->corridor.reset( startRef, start );
		bot->corridor.setCorridor( end, path, pathCount );
		bot->needReplan = false;
		bot->offMesh = false;
		return i;
	}

	return -1;
}

static bool withinRadiusOfOffMeshConnection( const Bot_t *bot, rVec pos, rVec off, dtPolyRef conPoly )
{
	const dtOffMeshConnection *con = bot->nav->mesh->getOffMeshConnectionByRef( conPoly );
	if ( !con )
	{
		return false;
	}

	if ( dtVdist2DSqr( pos, off ) < con->rad * con->rad )
	{
		return true;
	}

	return false;
}

static bool overOffMeshConnectionStart( const Bot_t *bot, rVec pos )
{
	if ( bot->numCorners < 1 )
	{
		return false;
	}
	int corner = bot->numCorners - 1;
	const bool offMeshConnection = ( bot->cornerFlags[ corner ] & DT_STRAIGHTPATH_OFFMESH_CONNECTION ) ? true : false;

	if ( offMeshConnection )
	{
		return withinRadiusOfOffMeshConnection(
			bot, pos, rVec::Load( bot->cornerVerts + corner * 3 ), bot->cornerPolys[ corner ] );
	}
	return false;
}

bool G_IsBotOverNavcon( int botClientNum )
{
	rVec spos;
	Bot_t *bot = &agents[ botClientNum ];
	GetEntPosition( botClientNum, spos );
	return overOffMeshConnectionStart( bot, spos );
}

const char *G_BotNavconHandler( int botClientNum )
{
	Bot_t *bot = &agents[ botClientNum ];
	if ( !bot->offMesh || !bot->nav )
	{
		return nullptr;
	}

	const dtOffMeshConnection *connection = bot->nav->mesh->getOffMeshConnectionByRef( bot->offMeshPoly );
	if ( !connection || !connection->userId ||
	     connection->userId > static_cast<unsigned int>( bot->nav->process->con.offMeshConCount ) )
	{
		return nullptr;
	}

	// Detour user IDs are 1-based; luaFunctions is a 0-based array.
	const std::string &name = bot->nav->process->con.luaFunctions[ connection->userId - 1 ];
	if ( !name.empty() && bot->failedNavconPoly == bot->offMeshPoly )
	{
		// Let the normal behavior and native off-mesh traversal recover from a
		// failed Lua handler. Keep the link in pathfinding; excluding every Lua
		// link can leave the bot without any route at all.
		return nullptr;
	}
	return name.empty() ? nullptr : name.c_str();
}

bool G_BotNavconInfo( int botClientNum, glm::vec3 &start, glm::vec3 &finish, bool &atExit )
{
	Bot_t *bot = &agents[ botClientNum ];
	if ( !bot->offMesh || !G_BotNavconHandler( botClientNum ) )
	{
		return false;
	}
	start = bot->offMeshStart.ToQuake();
	finish = bot->offMeshEnd.ToQuake();
	glm::vec3 pos = VEC2GLM( g_entities[ botClientNum ].s.origin );
	const dtOffMeshConnection *connection = bot->nav->mesh->getOffMeshConnectionByRef( bot->offMeshPoly );
	float radius = connection ? connection->rad : 0.0f;
	atExit = glm::distance2( glm::vec2( pos ), glm::vec2( finish ) ) <= radius * radius
	      && std::abs( pos.z - finish.z ) <= STEPSIZE;
	return true;
}

void G_BotCompleteNavcon( int botClientNum, bool failed )
{
	if ( botClientNum >= 0 && botClientNum < MAX_CLIENTS )
	{
		Bot_t &bot = agents[ botClientNum ];
		bot.offMesh = false;
		bot.needReplan = true;
		if ( failed )
		{
			bot.failedNavconUntil = level.time + 2000;
			bot.failedNavconPoly = bot.offMeshPoly;
		}
	}
}

static void G_UpdatePathCorridor( Bot_t *bot, rVec spos, botRouteTargetInternal target )
{
	bot->corridor.movePosition( spos, bot->nav->query, &bot->filter );

	if ( target.type == botRouteTargetType_t::BOT_TARGET_DYNAMIC )
	{
		bot->corridor.moveTargetPosition( target.pos, bot->nav->query, &bot->filter );
	}

	if ( !bot->corridor.isValid( MAX_PATH_LOOKAHEAD, bot->nav->query, &bot->filter ) )
	{
		bot->corridor.trimInvalidPath( bot->corridor.getFirstPoly(), spos, bot->nav->query, &bot->filter );
		bot->needReplan = true;
	}

	FindWaypoints( bot, bot->cornerVerts, bot->cornerFlags, bot->cornerPolys, &bot->numCorners, MAX_CORNERS );
}

// return false if the bot has no next corner in mind, and true otherwise
// currently, this uses closestPointOnPolyBoundary as an approximation
bool G_BotPathNextCorner( int botClientNum, glm::vec3 &result )
{
	Bot_t *bot = &agents[ botClientNum ];
	gentity_t *ent = &g_entities[ botClientNum ];
	if ( bot->numCorners <= 0 )
	{
		return false;
	}
	dtPolyRef firstPoly = bot->corridor.getFirstPoly();
	rVec corner{};
	rVec ownPos( VEC2GLM( ent->s.origin ) );
	bot->nav->query->closestPointOnPolyBoundary( firstPoly, ownPos, corner ); // FIXME: check error
	result = corner.ToQuake();
	return true;
}

void G_BotUpdatePath( int botClientNum, const botRouteTarget_t *target, botNavCmd_t *cmd )
{
	rVec spos;
	rVec epos;
	Bot_t *bot = &agents[ botClientNum ];
	botRouteTargetInternal rtarget;

	if ( !cmd || !target )
	{
		return;
	}
	cmd->routeFailed = false;
	if ( bot->failedNavconUntil && level.time >= bot->failedNavconUntil
	  && ( !bot->offMesh || bot->offMeshPoly != bot->failedNavconPoly ) )
	{
		bot->failedNavconUntil = 0;
		bot->failedNavconPoly = 0;
	}

	GetEntPosition( botClientNum, spos );
	const bool grounded = g_entities[ botClientNum ].client->ps.groundEntityNum != ENTITYNUM_NONE;

	rtarget = *target;
	epos = rtarget.pos;

	G_UpdatePathCorridor( bot, spos, rtarget );

	if ( !bot->offMesh )
	{
		// A ground navmesh cannot provide a complete route from a bot in mid-air.
		// Keep the current corridor for steering and retry replanning after landing.
		if ( grounded && bot->needReplan )
		{
			if ( FindRoute( bot, spos, rtarget, false ) )
			{
				bot->needReplan = false;
			}
			else
			{
				cmd->routeFailed = true;
			}
		}
		else if ( grounded && !bot->needReplan
		          && BotShouldReplanForTraffic( bot )
		          && FindRoute( bot, spos, rtarget, false ) )
		{
			// Steering and off-mesh checks need the corners of the replacement corridor.
			FindWaypoints( bot, bot->cornerVerts, bot->cornerFlags, bot->cornerPolys,
			               &bot->numCorners, MAX_CORNERS );
		}

		cmd->havePath = !bot->needReplan;

		if ( overOffMeshConnectionStart( bot, spos ) )
		{
			dtPolyRef refs[ 2 ];
			rVec start;
			rVec end;
			// numCorners is guaranteed to be >= 1 here
			dtPolyRef con = bot->cornerPolys[ bot->numCorners - 1 ];

			if ( bot->corridor.moveOverOffmeshConnection( con, refs, start, end, bot->nav->query ) )
			{
				bot->offMesh = true;
				bot->offMeshPoly = con;
				bot->offMeshEnd = end;
				bot->offMeshStart = start;

				// save some characteristics about the connection in the bot's mind, for later use
				// this happens quite rarely, so we can afford a square root for the
				// distance here
				gentity_t *self = &g_entities[ botClientNum ];
				self->botMind->lastNavconTime = level.time;
				glm::vec3 nextCorner = glm::vec3( end[ 0 ], end[ 2 ], end[ 1 ] );
				glm::vec3 ownPos = VEC2GLM( self->s.origin );
				// HACK: if the bot wants to move upward, make the distance
				// positive, make it negative otherwise
				self->botMind->lastNavconDistance = glm::distance( ownPos , nextCorner );
				if ( nextCorner.z - ownPos.z < 0 )
				{
					self->botMind->lastNavconDistance = -self->botMind->lastNavconDistance;
				}
			}
		}

		dtPolyRef firstPoly = bot->corridor.getFirstPoly();
		dtPolyRef lastPoly = bot->corridor.getLastPoly();

		if ( !PointInPoly( bot, firstPoly, spos ) ||
		   ( rtarget.type == botRouteTargetType_t::BOT_TARGET_DYNAMIC
		     && !PointInPolyExtents( bot, lastPoly, epos, rtarget.polyExtents ) ) )
		{
			bot->needReplan = true;
		}

		rVec rdir;
		BotCalcSteerDir( bot, rdir );
		cmd->dir = rdir.ToQuake();

		cmd->directPathToGoal = bot->numCorners <= 1;

		cmd->pos = rVec::Load( bot->corridor.getPos() ).ToQuake();

		// if there are no corners, we have reached the goal
		// FIXME: this must be done because of a weird bug where the target is not reachable even if
		// the path was checked for a partial path beforehand
		if ( bot->numCorners == 0 )
		{
			cmd->tpos = cmd->pos;
		}
		else
		{
			rVec tpos = rVec::Load( bot->corridor.getTarget() );

			float height;
			if ( dtStatusSucceed( bot->nav->query->getPolyHeight( bot->corridor.getLastPoly(), tpos, &height ) ) )
			{
				tpos[ 1 ] = height;
			}
			cmd->tpos = tpos.ToQuake();
		}
	}

	if ( bot->offMesh )
	{
		glm::vec3 start = bot->offMeshStart.ToQuake();
		glm::vec3 end = bot->offMeshEnd.ToQuake();

		glm::vec3 pos = VEC2GLM( g_entities[ botClientNum ].s.origin );
		start[ 2 ] = pos[ 2 ];
		end[ 2 ] = pos[ 2 ];

		cmd->pos = ProjectPointOntoVectorBounded( pos, start, end );

		cmd->directPathToGoal = false;
		cmd->dir = end - pos;
		VectorNormalize( cmd->dir );

		rVec tpos = rVec::Load( bot->corridor.getTarget() );
		float height;
		if ( dtStatusSucceed( bot->nav->query->getPolyHeight( bot->corridor.getLastPoly(), tpos, &height ) ) )
		{
			tpos[ 1 ] = height;
		}
		cmd->tpos = tpos.ToQuake();

		cmd->havePath = true;

		if ( !G_BotNavconHandler( botClientNum )
		  && withinRadiusOfOffMeshConnection( bot, spos, bot->offMeshEnd, bot->offMeshPoly ) )
		{
			bot->offMesh = false;
			if ( bot->failedNavconPoly == bot->offMeshPoly )
			{
				bot->failedNavconPoly = 0;
				bot->failedNavconUntil = 0;
			}
		}
	}
}

bool BotFindRandomPointInRadius( int botClientNum, const glm::vec3 &origin, glm::vec3 &point, float radius )
{
	rVec rorigin(origin);
	rVec nearPoint;
	dtPolyRef nearPoly;

	point = { 0, 0, 0 };

	Bot_t *bot = &agents[ botClientNum ];

	if ( !BotFindNearestPoly( bot, rorigin, &nearPoly, nearPoint ) )
	{
		return false;
	}

	dtPolyRef randRef;
	dtStatus status = bot->nav->query->findRandomPointAroundCircle( nearPoly, rorigin, radius, &bot->filter, BG_random, &randRef, nearPoint );

	if ( dtStatusFailed( status ) )
	{
		return false;
	}

	point = nearPoint.ToQuake();
	return true;
}

bool G_BotNavTrace( int botClientNum, botTrace_t *trace, const glm::vec3& start, const glm::vec3& end )
{
	dtPolyRef startRef;
	dtStatus status;
	rVec extents( 75, 96, 75 );
	rVec spos(start);
	rVec epos(end);

	*trace = {};

	Bot_t *bot = &agents[ botClientNum ];

	status = bot->nav->query->findNearestPoly( spos, extents, &bot->filter, &startRef, nullptr );
	if ( dtStatusFailed( status ) || startRef == 0 )
	{
		//try larger extents
		extents[ 1 ] += 500;
		status = bot->nav->query->findNearestPoly( spos, extents, &bot->filter, &startRef, nullptr );
		if ( dtStatusFailed( status ) || startRef == 0 )
		{
			return false;
		}
	}

	rVec unusedNormal;
	status = bot->nav->query->raycast( startRef, spos, epos, &bot->filter, &trace->frac, unusedNormal, nullptr, nullptr, 0 );
	return !dtStatusFailed( status );
}

std::map<int, saved_obstacle_t> savedObstacles;
std::map<int, std::array<dtObstacleRef, MAX_NAV_DATA>> obstacleHandles; // handles of detour's obstacles, if any

static dtStatus AddNavObstacle( NavData_t &nav, const glm::vec3 &qmins, const glm::vec3 &qmaxs,
                                dtObstacleRef *handle )
{
	const dtTileCacheParams *params = nav.cache->getParams();
	float offset = params->walkableRadius;

	rVec rmins(qmins);
	rVec rmaxs(qmaxs);

	// offset bbox by agent radius like the navigation mesh was originally made
	rmins[ 0 ] -= offset;
	rmins[ 2 ] -= offset;

	rmaxs[ 0 ] += offset;
	rmaxs[ 2 ] += offset;

	// offset mins down by agent height so obstacles placed on ledges are handled correctly
	rmins[ 1 ] -= params->walkableHeight;

	return nav.cache->addBoxObstacle( rmins, rmaxs, handle );
}

bool BotRestoreNavObstacles( NavData_t &nav, int navIndex )
{
	std::map<int, dtObstacleRef> replacementHandles;
	for ( const auto &entry : savedObstacles )
	{
		const auto &box = entry.second.bbox;
		dtObstacleRef handle = 0;
		if ( dtStatusFailed( AddNavObstacle( nav, box.mins, box.maxs, &handle ) ) )
			return false;

		// Drain each request so the tile cache's fixed request and update
		// queues cannot overflow while restoring a busy map.
		bool upToDate = false;
		while ( !upToDate )
		{
			if ( dtStatusFailed( nav.cache->update( 0, nav.mesh, &upToDate ) ) )
				return false;
		}
		replacementHandles.emplace( entry.first, handle );
	}

	for ( const auto &entry : replacementHandles )
	{
		auto result = obstacleHandles.emplace( entry.first, std::array<dtObstacleRef, MAX_NAV_DATA>{} );
		if ( result.second )
			result.first->second.fill( static_cast<dtObstacleRef>( -1 ) );
		result.first->second[navIndex] = entry.second;
	}
	return true;
}

void G_BotAddObstacle( const glm::vec3 &qmins, const glm::vec3 &qmaxs, int obstacleNum )
{
	savedObstacles[obstacleNum] = { navMeshLoaded == navMeshStatus_t::LOADED, { qmins, qmaxs } };
	if ( navMeshLoaded != navMeshStatus_t::LOADED )
	{
		return;
	}

	std::array<dtObstacleRef, MAX_NAV_DATA> handles;
	std::fill(handles.begin(), handles.end(), (unsigned int)-1);
	for ( int i = 0; i < numNavData; i++ )
	{
		NavData_t *nav = &BotNavData[ i ];

		AddNavObstacle( *nav, qmins, qmaxs, &handles[i] );
	}
	auto result = obstacleHandles.insert({obstacleNum, std::move(handles)});
	if ( !result.second )
	{
		Log::Warn("Insertion of obstacle %i failed. Was an obstacle of this number inserted already?", obstacleNum);
	}
}

// We do lazy load navmesh when bots are added. The downside is that this means
// map entities are loaded before the navmesh are. This workaround does keep
// those obstacle (such as doors and buildables) in mind until when navmesh is
// finally loaded, or generated.
void BotAddSavedObstacles()
{
	for ( auto &obstacle : savedObstacles )
	{
		if ( !obstacle.second.added )
			G_BotAddObstacle(obstacle.second.bbox.mins, obstacle.second.bbox.maxs, obstacle.first);
		obstacle.second.added = true;
	}
}

void G_BotRemoveObstacle( int obstacleNum )
{
	auto obstacle = savedObstacles.find(obstacleNum);
	if (obstacle != savedObstacles.end()) {
		savedObstacles.erase(obstacle);
	}

	auto iterator = obstacleHandles.find(obstacleNum);
	if (iterator != obstacleHandles.end()) {
		for ( int i = 0; i < numNavData; i++ )
		{
			NavData_t *nav = &BotNavData[ i ];
			std::array<dtObstacleRef, MAX_NAV_DATA> &handles = iterator->second;
			if ( nav->cache->getObstacleCount() <= 0 )
			{
				continue;
			}
			if ( handles[i] != (unsigned int)-1 )
			{
				nav->cache->removeObstacle( handles[i] );
			}
		}
		obstacleHandles.erase(iterator);
	}
}

void G_BotUpdateObstacles()
{
	for ( int i = 0; i < numNavData; i++ )
	{
		NavData_t *nav = &BotNavData[ i ];
		nav->cache->update( 0, nav->mesh );
	}
}
