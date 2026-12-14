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
#include "sgame/sg_local.h"
#include "sgame/sg_bot_public.h"

#include <unordered_map>

static Cvar::Cvar<float> g_bot_trafficCost(
	"g_bot_trafficCost", "Same-team traffic avoidance cost for bot route searches (positive values; 0 disables)",
	Cvar::NONE, 25.0f );
static Cvar::Cvar<int> g_bot_trafficRefreshInterval(
	"g_bot_trafficRefreshInterval", "Minimum milliseconds between bot traffic snapshot rebuilds (0 for every server frame)",
	Cvar::NONE, 100 );

namespace
{
constexpr int TRAFFIC_REPLAN_INTERVAL = 2000;
constexpr float TRAFFIC_RADIUS = 256.0f;
constexpr float TRAFFIC_VERTICAL_RANGE = 96.0f;
using TrafficCosts = std::unordered_map<dtPolyRef, float>;

struct TrafficSnapshot
{
	TrafficCosts total;
	std::array<TrafficCosts, MAX_CLIENTS> perBot;
};

TrafficSnapshot trafficSnapshots[MAX_NAV_DATA][NUM_TEAMS];
Util::optional<int> lastTrafficRefreshTime;

float TeammateTraffic( const TrafficSnapshot &snapshot, int clientNum, dtPolyRef ref )
{
	const auto total = snapshot.total.find( ref );
	if ( total == snapshot.total.end() )
	{
		return 0.0f;
	}
	const auto &ownCosts = snapshot.perBot[clientNum];
	const auto own = ownCosts.find( ref );
	return total->second - ( own == ownCosts.end() ? 0.0f : own->second );
}

class BotRouteQueryFilter final : public dtQueryFilter
{
public:
	BotRouteQueryFilter( const dtQueryFilter &base, const Bot_t *bot,
	                     const TrafficSnapshot *snapshot, int clientNum, float strength )
		: dtQueryFilter( base ), bot( bot ), snapshot( snapshot ), clientNum( clientNum ), strength( strength ) {}

	float getCost( const float *pa, const float *pb,
	                const dtPolyRef prevRef, const dtMeshTile *prevTile, const dtPoly *prevPoly,
	                const dtPolyRef curRef, const dtMeshTile *curTile, const dtPoly *curPoly,
	                const dtPolyRef nextRef, const dtMeshTile *nextTile, const dtPoly *nextPoly ) const override
	{
		const float base = dtQueryFilter::getCost( pa, pb, prevRef, prevTile, prevPoly,
		                                           curRef, curTile, curPoly, nextRef, nextTile, nextPoly );
		float cost = base;
		if ( snapshot && strength > 0.0f )
		{
			cost *= 1.0f + strength * TeammateTraffic( *snapshot, clientNum, curRef );
		}
		if ( bot && level.time < bot->failedApproachUntil )
		{
			for ( dtPolyRef ref : bot->failedApproachPolys )
			{
				if ( ref && ref == curRef )
				{
					cost *= 100.0f;
					break;
				}
			}
		}
		return cost;
	}

private:
	const Bot_t *bot;
	const TrafficSnapshot *snapshot;
	int clientNum;
	float strength;
};

const TrafficSnapshot &GetTrafficSnapshot( const Bot_t *bot )
{
	const int team = g_entities[bot->clientNum].client->pers.team;
	return trafficSnapshots[bot->nav - BotNavData][team];
}

void BuildTrafficSnapshotsForMesh( int navIndex )
{
	const NavData_t &nav = BotNavData[navIndex];
	auto &snapshots = trafficSnapshots[navIndex];
	for ( auto &snapshot : snapshots )
	{
		snapshot.total.clear();
		for ( auto &ownCosts : snapshot.perBot )
		{
			ownCosts.clear();
		}
	}

	const dtQueryFilter filter;
	for ( int clientNum = 0; clientNum < level.maxclients; ++clientNum )
	{
		const gentity_t *ent = &g_entities[clientNum];
		const gclient_t *client = ent->client;
		if ( !ent->inuse || !client || !client->pers.isBot || client->pers.connected != CON_CONNECTED
		  || client->pers.team == TEAM_NONE || client->ps.stats[ STAT_HEALTH ] <= 0 )
		{
			continue;
		}

		auto &snapshot = snapshots[client->pers.team];
		auto &ownCosts = snapshot.perBot[clientNum];
		// rVec converts game (x, y, z) to Detour (x, z, y).
		const rVec position( VEC2GLM( client->ps.origin ) );
		const rVec extents( TRAFFIC_RADIUS, TRAFFIC_VERTICAL_RANGE, TRAFFIC_RADIUS );
		constexpr int MAX_LOCAL_POLYS = MAX_BOT_PATH;
		dtPolyRef polys[ MAX_LOCAL_POLYS ];
		int polyCount = 0;
		if ( dtStatusFailed( nav.query->queryPolygons( position, extents, &filter,
		                                                   polys, &polyCount, MAX_LOCAL_POLYS ) ) )
		{
			continue;
		}
		for ( int p = 0; p < polyCount; ++p )
		{
			const dtMeshTile *tile = nullptr;
			const dtPoly *poly = nullptr;
			if ( dtStatusFailed( nav.mesh->getTileAndPolyByRef( polys[ p ], &tile, &poly ) ) )
			{
				continue;
			}
			rVec center{};
			for ( int v = 0; v < poly->vertCount; ++v )
			{
				VectorAdd( center, tile->verts + poly->verts[ v ] * 3, center );
			}
			VectorScale( center, 1.0f / poly->vertCount, center );
			if ( fabsf( center[ 1 ] - position[ 1 ] ) > TRAFFIC_VERTICAL_RANGE )
			{
				continue;
			}
			const float distance = dtVdist2D( center, position );
			if ( distance < TRAFFIC_RADIUS )
			{
				const float falloff = 1.0f - distance / TRAFFIC_RADIUS;
				const float weight = falloff * falloff;
				ownCosts.emplace( polys[ p ], weight );
				snapshot.total[polys[ p ]] += weight;
			}
		}
	}
}
}

void G_BotBuildTrafficSnapshots()
{
	if ( g_bot_trafficCost.Get() <= 0.0f )
	{
		lastTrafficRefreshTime = Util::nullopt;
		return;
	}

	if ( lastTrafficRefreshTime && level.time >= *lastTrafficRefreshTime
	  && level.time - *lastTrafficRefreshTime < g_bot_trafficRefreshInterval.Get() )
	{
		return;
	}
	lastTrafficRefreshTime = level.time;

	for ( int navIndex = 0; navIndex < numNavData; ++navIndex )
	{
		BuildTrafficSnapshotsForMesh( navIndex );
	}
}

void BotResetTrafficSnapshots()
{
	lastTrafficRefreshTime = Util::nullopt;
	for ( auto &meshSnapshots : trafficSnapshots )
	{
		for ( auto &snapshot : meshSnapshots )
		{
			snapshot = {};
		}
	}
}

dtStatus BotFindPathWithTraffic( Bot_t *bot, dtPolyRef startRef, dtPolyRef endRef,
	                             const rVec &start, const rVec &end, dtPolyRef *path,
	                             int *pathCount, int maxPath )
{
	const float strength = g_bot_trafficCost.Get();
	const bool avoidFailedApproach = bot && level.time < bot->failedApproachUntil;
	const bool hasClient = bot && g_entities[bot->clientNum].client;
	const TrafficSnapshot *snapshot = nullptr;
	if ( strength > 0.0f && hasClient && startRef != endRef )
	{
		const TrafficSnapshot &candidate = GetTrafficSnapshot( bot );
		if ( !candidate.total.empty() ) snapshot = &candidate;
	}
	if ( !avoidFailedApproach && !snapshot )
	{
		return bot->nav->query->findPath( startRef, endRef, start, end,
		                                 &bot->filter, path, pathCount, maxPath );
	}
	BotRouteQueryFilter routeFilter( bot->filter, bot, snapshot, bot->clientNum, strength );
	dtStatus status = bot->nav->query->findPath( startRef, endRef, start, end,
	                                            &routeFilter, path, pathCount, maxPath );
	const bool complete = !dtStatusFailed( status )
	                   && !dtStatusDetail( status, DT_PARTIAL_RESULT )
	                   && !dtStatusDetail( status, DT_BUFFER_TOO_SMALL )
	                   && *pathCount > 0 && path[ *pathCount - 1 ] == endRef;
	if ( complete )
	{
		return status;
	}
	if ( avoidFailedApproach && snapshot )
	{
		BotRouteQueryFilter avoidanceOnly( bot->filter, bot, nullptr, bot->clientNum, 0.0f );
		status = bot->nav->query->findPath( startRef, endRef, start, end,
		                                  &avoidanceOnly, path, pathCount, maxPath );
		const bool avoidanceComplete = !dtStatusFailed( status )
		                            && !dtStatusDetail( status, DT_PARTIAL_RESULT )
		                            && !dtStatusDetail( status, DT_BUFFER_TOO_SMALL )
		                            && *pathCount > 0 && path[ *pathCount - 1 ] == endRef;
		if ( avoidanceComplete ) return status;
	}

	// Congestion is advisory: retry with Detour's original area costs on every
	// weighted-search failure or incomplete result before reporting route failure.
	return bot->nav->query->findPath( startRef, endRef, start, end,
	                                 &bot->filter, path, pathCount, maxPath );
}

bool BotShouldReplanForTraffic( Bot_t *bot )
{
	if ( !bot || !bot->nav || g_bot_trafficCost.Get() <= 0.0f
	  || level.time < bot->trafficReplanTime )
	{
		return false;
	}
	bot->trafficReplanTime = level.time + TRAFFIC_REPLAN_INTERVAL + ( bot->clientNum * 37 ) % 500;

	const gentity_t *self = &g_entities[ bot->clientNum ];
	if ( !self->client || bot->corridor.getPathCount() <= 1 )
	{
		return false;
	}

	const dtPolyRef *path = bot->corridor.getPath();
	const int pathCount = std::min( bot->corridor.getPathCount(), MAX_PATH_LOOKAHEAD );
	const TrafficSnapshot &snapshot = GetTrafficSnapshot( bot );
	for ( int p = 1; p < pathCount; ++p )
	{
		if ( !bot->nav->query->isValidPolyRef( path[ p ], &bot->filter ) )
		{
			break;
		}
		if ( TeammateTraffic( snapshot, bot->clientNum, path[ p ] ) > 0.0f )
		{
			return true;
		}
	}

	return false;
}

/*
====================
bot_local.cpp

All vectors used as inputs and outputs to functions here are assumed to
use detour/recast's coordinate system

The rVec( const glm::vec3 & ) constructor can be used to convert vector
from the Quake to the Recast coordinate system
====================
*/

void BotCalcSteerDir( Bot_t *bot, rVec &dir )
{
	if ( bot->numCorners <= 0 )
	{
		VectorClear( dir );
		return;
	}

	const int ip0 = 0;
	// Use the second corner when it exists, otherwise reuse the only valid
	// corner. Corner 1 is not valid when numCorners is 1.
	const int ip1 = std::min( 1, bot->numCorners - 1 );
	const rVec p0 = rVec::Load( bot->cornerVerts + ip0 * 3 );
	const rVec p1 = rVec::Load( bot->cornerVerts + ip1 * 3 );
	rVec dir0, dir1;
	float len0, len1;
	rVec spos;

	VectorCopy( bot->corridor.getPos(), spos );

	VectorSubtract( p0, spos, dir0 );
	VectorSubtract( p1, spos, dir1 );
	dir0[ 1 ] = 0;
	dir1[ 1 ] = 0;

	len0 = VectorLength( dir0 );
	len1 = VectorLength( dir1 );
	if ( len1 > 0.001f )
	{
		VectorScale(dir1, 1.0f / len1, dir1);
	}

	dir[ 0 ] = dir0[ 0 ] - dir1[ 0 ]*len0*0.5f;
	dir[ 1 ] = 0;
	dir[ 2 ] = dir0[ 2 ] - dir1[ 2 ]*len0*0.5f;

	VectorNormalize( dir );
}

void FindWaypoints( Bot_t *bot, float *corners, unsigned char *cornerFlags, dtPolyRef *cornerPolys, int *numCorners, int maxCorners )
{
	if ( !bot->corridor.getPathCount() )
	{
		Log::Warn("FindWaypoints Called without a path!" );
		*numCorners = 0;
		return;
	}

	*numCorners = bot->corridor.findCorners( corners, cornerFlags, cornerPolys, maxCorners, bot->nav->query, &bot->filter );
}

bool PointInPolyExtents( Bot_t *bot, dtPolyRef ref, rVec point, rVec extents )
{
	rVec closest;

	if ( dtStatusFailed( bot->nav->query->closestPointOnPolyBoundary( ref, point, closest ) ) )
	{
		return false;
	}

	// use the bot's bbox as an epsilon because the navmesh is always at least that far from a boundary
	float maxRad = std::max( extents[ 0 ], extents[ 2 ] ) + 1;

	if ( fabsf( point[ 0 ] - closest[ 0 ] ) > maxRad )
	{
		return false;
	}

	if ( fabsf( point[ 2 ] - closest[ 2 ] ) > maxRad )
	{
		return false;
	}

	return true;
}

bool PointInPoly( Bot_t *bot, dtPolyRef ref, rVec point )
{
	gentity_t *ent = g_entities + bot->clientNum;

	return PointInPolyExtents( bot, ref, point, rVec( VEC2GLM( ent->r.maxs ) ) );
}

bool BotFindNearestPoly( Bot_t *bot, rVec coord, dtPolyRef *nearestPoly, rVec &nearPoint )
{
	rVec start( coord );
	rVec extents( 640, 96, 640 );
	dtStatus status;
	dtNavMeshQuery* navQuery = bot->nav->query;
	dtQueryFilter* navFilter = &bot->filter;

	status = navQuery->findNearestPoly( start, extents, navFilter, nearestPoly, nearPoint );
	if ( dtStatusFailed( status ) || *nearestPoly == 0 )
	{
		//try larger extents
		extents[ 1 ] += 900;
		status = navQuery->findNearestPoly( start, extents, navFilter, nearestPoly, nearPoint );
		if ( dtStatusFailed( status ) || *nearestPoly == 0 )
		{
			return false; // failed
		}
	}
	return true;
}

static void InvalidateRouteResults( Bot_t *bot )
{
	for ( int i = 0; i < MAX_ROUTE_CACHE; i++ )
	{
		dtRouteResult &res = bot->routeResults[ i ];

		if ( res.invalid )
		{
			continue;
		}

		if ( level.time - res.time > ROUTE_CACHE_TIME )
		{
			res.invalid = true;
			continue;
		}

		if ( !bot->nav->query->isValidPolyRef( res.startRef, &bot->filter ) )
		{
			res.invalid = true;
			continue;
		}

		if ( !bot->nav->query->isValidPolyRef( res.endRef, &bot->filter ) )
		{
			res.invalid = true;
			continue;
		}
	}
}

static dtRouteResult *FindRouteResult( Bot_t *bot, dtPolyRef start, dtPolyRef end )
{
	if ( bot->needReplan )
	{
		return nullptr; // force replan
	}

	for ( int i = 0; i < MAX_ROUTE_CACHE; i++ )
	{
		dtRouteResult &res = bot->routeResults[ i ];

		if ( res.invalid )
		{
			continue;
		}

		if ( res.startRef != start )
		{
			continue;
		}

		if ( res.endRef != end )
		{
			continue;
		}

		return &res;
	}

	return nullptr;
}

static void AddRouteResult( Bot_t *bot, dtPolyRef start, dtPolyRef end, dtStatus status )
{
	// only store route failures or partial results
	if ( !dtStatusFailed( status ) && !dtStatusDetail( status, DT_PARTIAL_RESULT ) )
	{
		return;
	}

	dtRouteResult *bestPos = nullptr;

	for ( int i = 0; i < MAX_ROUTE_CACHE; i++ )
	{
		dtRouteResult &res = bot->routeResults[ i ];

		if ( !bestPos || res.time < bestPos->time || res.invalid )
		{
			bestPos = &res;
		}
	}

	// add result
	bestPos->endRef = end;
	bestPos->startRef = start;
	bestPos->invalid = false;
	bestPos->time = level.time;
	bestPos->status = status;
}

bool FindRoute( Bot_t *bot, rVec s, botRouteTargetInternal rtarget, bool allowPartial )
{
	rVec start;
	rVec end;
	dtPolyRef startRef, endRef = 1;
	dtPolyRef pathPolys[ MAX_BOT_PATH ];
	dtStatus status;
	int pathNumPolys;

	InvalidateRouteResults( bot );
	const bool traceRoute = G_BotTraceClient() == bot->clientNum;

	if ( !BotFindNearestPoly( bot, s, &startRef, start ) )
	{
		if ( traceRoute )
		{
			glm::vec3 startPosition = s.ToQuake();
			Log::defaultLogger.WithoutSuppression().Notice(
				"bot %d route setup failed: could not find start nav polygon at (%.0f %.0f %.0f)",
				bot->clientNum, startPosition.x, startPosition.y, startPosition.z );
		}
		return false;
	}

	status = bot->nav->query->findNearestPoly( rtarget.pos, rtarget.polyExtents,
	                                           &bot->filter, &endRef, end );

	if ( dtStatusFailed( status ) || !endRef )
	{
		if ( traceRoute )
		{
			glm::vec3 extents = rtarget.polyExtents.ToQuake();
			Log::defaultLogger.WithoutSuppression().Notice(
				"bot %d route setup failed: target did not project to navmesh (status 0x%x, extents %.0f %.0f %.0f)",
				bot->clientNum, status, extents.x, extents.y, extents.z );
		}
		return false;
	}

	// cache failed results
	dtRouteResult *res = FindRouteResult( bot, startRef, endRef );

	if ( res )
	{
		if ( dtStatusFailed( res->status ) )
		{
			if ( traceRoute )
			{
				Log::defaultLogger.WithoutSuppression().Notice(
					"bot %d route setup failed: cached path search failure (status 0x%x, start poly %llu, target poly %llu)",
					bot->clientNum, res->status, static_cast<unsigned long long>( startRef ),
					static_cast<unsigned long long>( endRef ) );
			}
			return false;
		}

		if ( dtStatusDetail( res->status, DT_PARTIAL_RESULT ) && !allowPartial )
		{
			if ( traceRoute )
			{
				Log::defaultLogger.WithoutSuppression().Notice(
					"bot %d route setup failed: cached path is partial (start poly %llu, target poly %llu)",
					bot->clientNum, static_cast<unsigned long long>( startRef ),
					static_cast<unsigned long long>( endRef ) );
			}
			return false;
		}
	}

	status = BotFindPathWithTraffic( bot, startRef, endRef, start, end,
	                              pathPolys, &pathNumPolys, MAX_BOT_PATH );

	AddRouteResult( bot, startRef, endRef, status );

	if ( dtStatusFailed( status ) )
	{
		if ( traceRoute )
		{
			Log::defaultLogger.WithoutSuppression().Notice(
				"bot %d route setup failed: path search returned failure (status 0x%x, start poly %llu, target poly %llu, partial %d, buffer too small %d)",
				bot->clientNum, status, static_cast<unsigned long long>( startRef ),
				static_cast<unsigned long long>( endRef ),
				dtStatusDetail( status, DT_PARTIAL_RESULT ), dtStatusDetail( status, DT_BUFFER_TOO_SMALL ) );
		}
		return false;
	}

	if ( pathNumPolys <= 0
	  || ( !allowPartial && ( dtStatusDetail( status, DT_PARTIAL_RESULT )
	                       || dtStatusDetail( status, DT_BUFFER_TOO_SMALL )
	                       || pathPolys[ pathNumPolys - 1 ] != endRef ) ) )
	{
		if ( traceRoute )
		{
			Log::defaultLogger.WithoutSuppression().Notice(
				"bot %d route setup failed: path did not reach target (status 0x%x, path polygons %d, start poly %llu, target poly %llu, partial %d, buffer too small %d)",
				bot->clientNum, status, pathNumPolys, static_cast<unsigned long long>( startRef ),
				static_cast<unsigned long long>( endRef ),
				dtStatusDetail( status, DT_PARTIAL_RESULT ), dtStatusDetail( status, DT_BUFFER_TOO_SMALL ) );
		}
		return false;
	}

	bot->corridor.reset( startRef, start );
	bot->corridor.setCorridor( end, pathPolys, pathNumPolys );

	bot->needReplan = false;
	bot->offMesh = false;
	return true;
}
