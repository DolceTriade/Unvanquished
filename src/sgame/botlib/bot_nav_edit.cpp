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
#include "common/cm/cm_public.h"
#include "sgame/sg_local.h"
#include "sgame/sg_bot_util.h"
#include "DetourDebugDraw.h"
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverloaded-virtual"
#endif
#include "DebugDraw.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
#include "bot_navdraw.h"
#include "shared/bot_nav_shared.h"

static const int DEFAULT_CONNECTION_SIZE = 50;

static bool GetPointPointedTo( NavData_t *nav, dtQueryFilter &filter, rVec &p )
{
	rVec extents;
	trace_t trace;
	dtPolyRef nearRef;

	VectorSet( extents, 640, 96, 640 );

	// Nav edit commands are only allowed in a local game, where the host is guaranteed to be in slot 0
	const playerState_t *ps = &g_clients[ 0 ].ps;

	glm::vec3 forward;
	AngleVectors( VEC2GLM( ps->viewangles ), &forward, nullptr, nullptr );

	glm::vec3 end = VEC2GLM( ps->origin ) + 8096.0f * forward;

	CM_BoxTrace( &trace, ps->origin, GLM4READ( end ), nullptr, nullptr, 0,
	             CONTENTS_SOLID | CONTENTS_PLAYERCLIP, 0, traceType_t::TT_AABB );

	rVec pos(VEC2GLM( trace.endpos ));
	if ( dtStatusFailed( nav->query->findNearestPoly( pos, extents, &filter, &nearRef, p ) ) || !nearRef )
	{
		return false;
	}

	return true;
}

// Check the Detour links created by the tile rebuild. A successful nearest-poly
// pick is not enough: the off-mesh connection may still fail to attach.
static bool NavconEndpointLinks( NavData_t *nav, const OffMeshConnection &connection,
                                 bool &startLinked, bool &endLinked )
{
	startLinked = endLinked = false;
	if ( !nav || !nav->mesh ) return false;
	int x, y;
	nav->mesh->calcTileLoc( connection.start, &x, &y );
	const dtMeshTile *tiles[ 32 ];
	const int count = nav->mesh->getTilesAt( x, y, tiles, 32 );
	for ( int t = 0; t < count; ++t )
	{
		const dtMeshTile &tile = *tiles[ t ];
		for ( int j = 0; j < tile.header->offMeshConCount; ++j )
		{
			const dtOffMeshConnection &con = tile.offMeshCons[ j ];
			const float *start = connection.start;
			const float *end = connection.end;
			if ( con.rad != connection.radius || !std::equal( start, start + 3, con.pos )
			     || !std::equal( end, end + 3, con.pos + 3 ) )
			{
				continue;
			}
			bool entry = false, exit = false;
			const dtPoly &poly = tile.polys[ con.poly ];
			for ( unsigned link = poly.firstLink; link != DT_NULL_LINK; link = tile.links[ link ].next )
			{
				const dtLink &edge = tile.links[ link ];
				if ( nav->mesh->isValidPolyRef( edge.ref ) )
				{
					entry |= edge.edge == 0;
					exit |= edge.edge == 1;
				}
			}
			startLinked |= entry;
			endLinked |= exit;
			if ( entry && exit )
			{
				return true;
			}
		}
	}
	return false;
}

// Detour stores both outgoing links on the connection polygon in the start
// tile. Inserting that tile also attaches links to loaded neighboring tiles.
static bool AddNavcon( NavData_t *nav, const dtQueryFilter &filter, const OffMeshConnection &original )
{
	auto &connections = nav->process->con;
	const int index = connections.offMeshConCount;
	if ( !connections.addConnection( original ) )
	{
		return false;
	}

	const char *name = BG_Class( nav->species )->name;
	int previousX, previousY;
	nav->mesh->calcTileLoc( original.start, &previousX, &previousY );
	auto rebuild = [&]( const OffMeshConnection &candidate )
	{
		float *vertices = connections.verts + index * 6;
		const float *start = candidate.start;
		const float *end = candidate.end;
		std::copy_n( start, 3, vertices );
		std::copy_n( end, 3, vertices + 3 );

		int x, y;
		nav->mesh->calcTileLoc( start, &x, &y );
		if ( x != previousX || y != previousY )
		{
			nav->cache->buildNavMeshTilesAt( previousX, previousY, nav->mesh );
		}
		previousX = x;
		previousY = y;
		nav->cache->buildNavMeshTilesAt( x, y, nav->mesh );
	};

	rebuild( original );
	bool startLinked, endLinked;
	if ( NavconEndpointLinks( nav, original, startLinked, endLinked ) )
	{
		return true;
	}

	constexpr float snapDistance = 50.0f;
	auto candidates = [&]( const rVec &point, bool linked )
	{
		std::vector<rVec> points{ point };
		if ( linked )
		{
			return points;
		}

		const rVec extents( snapDistance, snapDistance, snapDistance );
		dtPolyRef refs[ 64 ];
		int count = 0;
		if ( dtStatusFailed( nav->query->queryPolygons( point, extents, &filter, refs, &count, 64 ) ) )
		{
			return points;
		}
		auto add = [&]( const rVec &candidate )
		{
			if ( DistanceSquared( point, candidate ) <= snapDistance * snapDistance &&
			     std::none_of( points.begin(), points.end(), [&]( const rVec &existing )
			     {
				     return DistanceSquared( existing, candidate ) < 0.01f;
			     } ) )
			{
				points.push_back( candidate );
			}
		};
		for ( int i = 0; i < count; ++i )
		{
			const dtMeshTile *tile;
			const dtPoly *poly;
			if ( dtStatusFailed( nav->mesh->getTileAndPolyByRef( refs[ i ], &tile, &poly ) )
			     || poly->getType() != DT_POLYTYPE_GROUND )
			{
				continue;
			}
			rVec closest;
			if ( dtStatusSucceed( nav->query->closestPointOnPoly( refs[ i ], point, closest, nullptr ) ) )
			{
				add( closest );
				// Also try just inside the polygon when the projection lands on a seam.
				rVec inset;
				for ( int axis = 0; axis < 3; ++axis )
				{
					float sum = 0;
					for ( int v = 0; v < poly->vertCount; ++v )
					{
						sum += tile->verts[ poly->verts[ v ] * 3 + axis ];
					}
					inset[ axis ] = 0.9f * closest[ axis ] + 0.1f * sum / poly->vertCount;
				}
				rVec surface;
				if ( dtStatusSucceed( nav->query->closestPointOnPoly( refs[ i ], inset, surface, nullptr ) ) )
				{
					add( surface );
				}
			}
		}
		std::stable_sort( points.begin(), points.end(), [&]( const rVec &a, const rVec &b )
		{
			return DistanceSquared( point, a ) < DistanceSquared( point, b );
		} );
		if ( points.size() > 6 )
		{
			points.resize( 6 );
		}
		return points;
	};

	const auto starts = candidates( original.start, startLinked );
	const auto ends = candidates( original.end, endLinked );
	struct Attempt
	{
		rVec start, end;
		float distanceSquared;
	};
	std::vector<Attempt> attempts;
	for ( const rVec &start : starts )
	{
		for ( const rVec &end : ends )
		{
			const float distance = DistanceSquared( start, original.start ) + DistanceSquared( end, original.end );
			if ( distance > 0 )
			{
				attempts.push_back( { start, end, distance } );
			}
		}
	}
	std::stable_sort( attempts.begin(), attempts.end(), []( const Attempt &a, const Attempt &b )
	{
		return a.distanceSquared < b.distanceSquared;
	} );
	for ( const auto &attempt : attempts )
	{
		OffMeshConnection candidate = original;
		candidate.start = attempt.start;
		candidate.end = attempt.end;
		rebuild( candidate );
		if ( NavconEndpointLinks( nav, candidate, startLinked, endLinked ) )
		{
			Log::Notice( "%s: snapped navcon to linked polygons (start moved %.1f units, end moved %.1f units)",
			             name, std::sqrt( DistanceSquared( original.start, candidate.start ) ),
			             std::sqrt( DistanceSquared( original.end, candidate.end ) ) );
			return true;
		}
	}

	if ( !attempts.empty() )
	{
		rebuild( original );
		NavconEndpointLinks( nav, original, startLinked, endLinked );
	}
	Log::Warn( "%s: kept original navcon (start %s, end %s); no nearby candidate linked",
	           name, startLinked ? "linked" : "unlinked", endLinked ? "linked" : "unlinked" );
	return true;
}

static struct
{
	bool enabled;
	bool offBegin;
	bool shownodes;
	bool showportals;
	OffMeshConnection pc;
	rVec start;
	bool validPathStart;
	NavData_t *nav;
	dtQueryFilter filter; // default include-all filter
} cmd;

static void BotDrawNavEdit( DebugDrawQuake *dd )
{
	rVec p;

	if ( cmd.enabled && GetPointPointedTo( cmd.nav, cmd.filter, p ) )
	{
		unsigned int col = duRGBA( 255, 255, 255, 220 );
		dd->begin( DU_DRAW_LINES, 2.0f );
		duAppendCircle( dd, p[ 0 ], p[ 1 ], p[ 2 ], DEFAULT_CONNECTION_SIZE, col );

		if ( cmd.offBegin )
		{
			duAppendArc( dd, cmd.pc.start[ 0 ], cmd.pc.start[ 1 ], cmd.pc.start[ 2 ], p[ 0 ], p[ 1 ], p[ 2 ], 0.25f,
						0.6f, 0.6f, col );
			duAppendCircle( dd, cmd.pc.start[ 0 ], cmd.pc.start[ 1 ], cmd.pc.start[ 2 ], DEFAULT_CONNECTION_SIZE, col );
		}
		dd->end();
	}
}

static void DrawPath( Bot_t *bot, DebugDrawQuake &dd )
{
	dd.depthMask(false);
	const unsigned int spathCol = duRGBA(128,128,128,255);
	dd.begin(DU_DRAW_LINES, 3.0f);
	dd.vertex( bot->corridor.getPos(), spathCol );
	for (int i = 0; i < bot->numCorners; ++i)
		dd.vertex(bot->cornerVerts[i*3], bot->cornerVerts[i*3+1]+5.0f, bot->cornerVerts[i*3+2], spathCol);
	if ( bot->numCorners < MAX_CORNERS - 1 )
	{
		if ( bot->numCorners % 2 != 0 )
		{
			dd.vertex( &bot->cornerVerts[ ( bot->numCorners - 1 ) * 3 ], spathCol );
		}

		dd.vertex( bot->corridor.getTarget(), spathCol );
	}
	dd.end();
	dd.depthMask(true);
}

// This draws a red box around every obstacle. Each face are crossed.
// The high number of line doesn't look too ugly, (IMO) convey well the idea
// that it is impossible to go there, are actually helpful because more lines
// means it will be more likely that one line will be displayed right
// (see https://github.com/Unvanquished/Unvanquished/issues/2337 for the bug)
static void BotDebugDrawObstacle( DebugDrawQuake &dd, const glm::vec3 qmins, const glm::vec3 qmaxs )
{
	rVec rmins(qmins);
	rVec rmaxs(qmaxs);

	dd.depthMask(false);
	const unsigned int color = duRGBA(255,128,128,255);
	dd.begin(DU_DRAW_LINES, 4.0f);

	// The 8 edges that the cube has
	rVec corners[] = {
		{ rmins[0], rmins[1], rmins[2] },
		{ rmaxs[0], rmins[1], rmins[2] },
		{ rmins[0], rmaxs[1], rmins[2] },
		{ rmaxs[0], rmaxs[1], rmins[2] },
		{ rmins[0], rmins[1], rmaxs[2] },
		{ rmaxs[0], rmins[1], rmaxs[2] },
		{ rmins[0], rmaxs[1], rmaxs[2] },
		{ rmaxs[0], rmaxs[1], rmaxs[2] },
	};

	// The indices of the edges that makes up the cube's 6 faces.
	// Each face has 4 edges.
	int squares[][4] = {
		{0, 1, 2, 3},
		{0, 1, 4, 5},
		{0, 1, 6, 7},
		{2, 3, 4, 5},
		{2, 3, 6, 7},
		{4, 5, 6, 7},
	};
	for ( int *sq : squares )
	{
		dd.vertex(corners[sq[0]][0], corners[sq[0]][1], corners[sq[0]][2], color);
		dd.vertex(corners[sq[1]][0], corners[sq[1]][1], corners[sq[1]][2], color);
		dd.vertex(corners[sq[2]][0], corners[sq[2]][1], corners[sq[2]][2], color);
		dd.vertex(corners[sq[3]][0], corners[sq[3]][1], corners[sq[3]][2], color);

		dd.vertex(corners[sq[0]][0], corners[sq[0]][1], corners[sq[0]][2], color);
		dd.vertex(corners[sq[2]][0], corners[sq[2]][1], corners[sq[2]][2], color);
		dd.vertex(corners[sq[1]][0], corners[sq[1]][1], corners[sq[1]][2], color);
		dd.vertex(corners[sq[3]][0], corners[sq[3]][1], corners[sq[3]][2], color);

		dd.vertex(corners[sq[0]][0], corners[sq[0]][1], corners[sq[0]][2], color);
		dd.vertex(corners[sq[3]][0], corners[sq[3]][1], corners[sq[3]][2], color);
		dd.vertex(corners[sq[1]][0], corners[sq[1]][1], corners[sq[1]][2], color);
		dd.vertex(corners[sq[2]][0], corners[sq[2]][1], corners[sq[2]][2], color);
	}

	dd.end();
	dd.depthMask(true);
}

void BotDebugDrawMesh()
{
	static DebugDrawQuake dd;

	dd.init();

	if ( !cmd.enabled )
	{
		return;
	}

	if ( !cmd.nav )
	{
		return;
	}

	if ( !cmd.nav->mesh || !cmd.nav->query )
	{
		return;
	}

	if ( cmd.shownodes )
	{
		duDebugDrawNavMeshNodes( &dd, *cmd.nav->query );
	}

	if ( cmd.showportals )
	{
		duDebugDrawNavMeshPortals( &dd, *cmd.nav->mesh );
	}

	for ( auto &obstacle : savedObstacles )
	{
		BotDebugDrawObstacle( dd, obstacle.second.bbox.mins, obstacle.second.bbox.maxs );
	}

	duDebugDrawNavMeshWithClosedList(&dd, *cmd.nav->mesh, *cmd.nav->query, DU_DRAWNAVMESH_OFFMESHCONS | DU_DRAWNAVMESH_CLOSEDLIST);
	BotDrawNavEdit( &dd );

	for ( int i = 0; i < MAX_CLIENTS; i++ )
	{
		Bot_t *bot = &agents[ i ];

		if ( bot->nav == cmd.nav )
		{
			DrawPath( bot, dd );
		}
	}

	dd.sendCommands();
}

class NaveditCmd : public Cmd::StaticCmd
{
public:
	NaveditCmd() : StaticCmd( "navedit", "view and edit bot navmeshes" ) {}

	void Run( const Cmd::Args &args ) const override
	{
		const char *arg = nullptr;
		const char usage[] = "Usage: navedit enable/disable/save <navmesh>";

		if ( args.Argc() < 2 )
		{
			Print( usage );
			return;
		}

		arg = args.Argv( 1 ).c_str();

		if ( !Q_stricmp( arg, "enable" ) )
		{
			int i;
			if ( args.Argc() < 3 )
			{
				Print( usage );
				return;
			}
			if ( args.Argc() > 5 )
			{
				Print( usage );
				return;
			}

			G_BotNavInit( 0 );
			if ( navMeshLoaded != navMeshStatus_t::LOADED )
			{
				Log::Warn( "Couldn't load navmeshes" );
				return;
			}

			arg = args.Argv( 2 ).c_str();
			for ( i = 0; i < numNavData; i++ )
			{
				if ( !Q_stricmp( BG_Class( BotNavData[ i ].species )->name, arg ) )
				{
					cmd.nav = &BotNavData[ i ];
					break;
				}
			}

			if ( i == numNavData )
			{
				Print( "\'%s\' is not a valid navmesh name", arg );
				return;
			}

			if ( cmd.nav && cmd.nav->mesh && cmd.nav->cache && cmd.nav->query )
			{
				cmd.enabled = true;
				Cvar::SetValue( "r_debugSurface", "1" );
			}
		}
		else if ( !Q_stricmp( arg, "disable" ) )
		{
			cmd.enabled = false;
			Cvar::SetValue( "r_debugSurface", "0" );
		}
		else if ( !Q_stricmp( arg, "save" ) )
		{
			if ( !cmd.enabled )
			{
				return;
			}

			BotSaveOffMeshConnections( cmd.nav );
		}
		else
		{
			Print( usage );
		}
	}
};

class AddconCmd: public Cmd::StaticCmd
{
public:
	AddconCmd() : StaticCmd( "addcon", "add navcon connection (during navedit)" ) {}

	void Run( const Cmd::Args &args ) const override
	{
		const char usage[] = "Usage: addcon start <dir> [radius] [jetpack|luaFunction]\n"
		                     " addcon end";
		const char *arg = nullptr;

		if ( args.Argc() < 2 )
		{
			Print( usage );
			return;
		}

		arg = args.Argv( 1 ).c_str();

		if ( !Q_stricmp( arg, "start" ) )
		{
			if ( !cmd.enabled )
			{
				return;
			}

			if ( args.Argc() < 3 )
			{
				Print( usage );
				return;
			}

			arg = args.Argv( 2 ).c_str();

			if ( !Q_stricmp( arg, "oneway" ) )
			{
				cmd.pc.dir = 0;
			}
			else if ( !Q_stricmp( arg, "twoway" ) )
			{
				cmd.pc.dir = 1;
			}
			else
			{
				Print( "Invalid argument for direction, specify oneway or twoway" );
				return;
			}

			if ( GetPointPointedTo( cmd.nav, cmd.filter, cmd.pc.start ) )
			{
				cmd.pc.area = DT_TILECACHE_WALKABLE_AREA;
				cmd.pc.flag = POLYFLAGS_WALK;
				cmd.pc.userid = 0;
				cmd.pc.luaFunction.clear();
				cmd.pc.radius = DEFAULT_CONNECTION_SIZE;

				if ( args.Argc() >= 4 )
				{
					float val = 0.f;
					bool isRadius = Str::ToFloat( args.Argv( 3 ), val );
					if ( isRadius && val < 10.f )
					{
						Print( "Invalid argument for radius, must be 10 or more" );
						return;
					}
					if ( isRadius )
					{
						cmd.pc.radius = val;
					}
					else if ( args.Argc() == 4 && Q_stricmp( args.Argv( 3 ).c_str(), "jetpack" ) == 0 )
					{
						cmd.pc.flag = POLYFLAGS_JETPACK;
						cmd.pc.luaFunction.clear();
					}
					else if ( args.Argc() == 4 && !isRadius )
					{
						cmd.pc.luaFunction = args.Argv( 3 );
					}
					else
					{
						Print( "Invalid radius or handler" );
						return;
					}
				}
				if ( args.Argc() >= 5 )
				{
					const std::string &subArg = args.Argv( 4 );
					if ( Q_stricmp( subArg.c_str(), "jetpack" ) == 0 )
					{
						cmd.pc.flag = POLYFLAGS_JETPACK;
					}
					else if ( args.Argc() == 5 )
					{
						cmd.pc.luaFunction = subArg;
					}
					else
					{
						Print( usage );
						return;
					}
				}
				cmd.offBegin = true;
			}
		}
		else if ( !Q_stricmp( arg, "end" ) )
		{
			if ( !cmd.enabled )
			{
				return;
			}

			if ( !cmd.offBegin )
			{
				return;
			}

			if ( GetPointPointedTo( cmd.nav, cmd.filter, cmd.pc.end ) )
			{
				if ( !AddNavcon( cmd.nav, cmd.filter, cmd.pc ) )
				{
					Print( "Navcon limit reached" );
				}

				cmd.offBegin = false;
			}
		}
		else
		{
			Print( usage );
		}
	}
};

struct BulkNavconStart
{
	NavData_t *nav;
	rVec point;
};

static struct
{
	std::vector<BulkNavconStart> starts;
	std::vector<NavData_t *> selected;
	OffMeshConnection connection;
	dtQueryFilter filter;
	bool ready = false;
} bulkNavcon;

class NavconUiCmd: public Cmd::StaticCmd
{
public:
	NavconUiCmd() : StaticCmd( "navconui", "add a navcon to selected class navmeshes" ) {}

	void Run( const Cmd::Args &args ) const override
	{
		if ( args.Argc() < 2 )
		{
			Print( "Usage: navconui start <oneway|twoway> <radius> <walk|jetpack|luaFunction> <class...> | end | save <class...> | delete <class...> | cancel" );
			return;
		}
		const std::string action = args.Argv( 1 );
		if ( action == "cancel" )
		{
			bulkNavcon = {};
			return;
		}
		if ( action == "start" )
		{
			if ( args.Argc() < 6 )
			{
				Print( "navconui start requires direction, radius, type and at least one class" );
				return;
			}
			float radius = 0;
			if ( !Str::ToFloat( args.Argv( 3 ), radius ) || radius < 10 )
			{
				Print( "Navcon radius must be at least 10" );
				return;
			}
			if ( Q_stricmp( args.Argv( 2 ).c_str(), "twoway" ) && Q_stricmp( args.Argv( 2 ).c_str(), "oneway" ) )
			{
				Print( "Navcon direction must be oneway or twoway" );
				return;
			}
			OffMeshConnection connection{};
			connection.radius = radius;
			connection.area = DT_TILECACHE_WALKABLE_AREA;
			connection.flag = POLYFLAGS_WALK;
			connection.dir = !Q_stricmp( args.Argv( 2 ).c_str(), "twoway" ) ? 1 : 0;
			const std::string type = args.Argv( 4 );
			if ( type == "jetpack" ) connection.flag = POLYFLAGS_JETPACK;
			else if ( type != "walk" ) connection.luaFunction = type;

			G_BotNavInit( 0 );
			bulkNavcon = {};
			bulkNavcon.connection = connection;
			for ( int a = 5; a < args.Argc(); ++a )
			{
				const std::string name = args.Argv( a );
				for ( int i = 0; i < numNavData; ++i )
				{
					NavData_t *nav = &BotNavData[ i ];
					if ( Q_stricmp( BG_Class( nav->species )->name, name.c_str() ) || !nav->query || !nav->cache ) continue;
					bulkNavcon.selected.push_back( nav );
					rVec point;
					if ( GetPointPointedTo( nav, bulkNavcon.filter, point ) )
					{
						bulkNavcon.starts.push_back( { nav, point } );
					}
					else
					{
						Print( "Skipped %s: start endpoint is outside its navmesh", BG_Class( nav->species )->name );
					}
					break;
				}
			}
			bulkNavcon.ready = !bulkNavcon.starts.empty();
			Print( "Navcon start captured for %d selected meshes", int( bulkNavcon.starts.size() ) );
			return;
		}
		if ( action == "save" )
		{
			G_BotNavInit( 0 );
			int saved = 0;
			for ( int a = 2; a < args.Argc(); ++a )
			{
				const std::string name = args.Argv( a );
				for ( int i = 0; i < numNavData; ++i )
				{
					NavData_t *nav = &BotNavData[ i ];
					if ( !Q_stricmp( BG_Class( nav->species )->name, name.c_str() ) )
					{
						BotSaveOffMeshConnections( nav );
						++saved;
						break;
					}
				}
			}
			Print( "Saved navcons for %d selected meshes", saved );
			return;
		}
		if ( action == "delete" )
		{
			G_BotNavInit( 0 );
			int deleted = 0;
			for ( int a = 2; a < args.Argc(); ++a )
			{
				const std::string name = args.Argv( a );
				for ( int i = 0; i < numNavData; ++i )
				{
					NavData_t *nav = &BotNavData[ i ];
					if ( Q_stricmp( BG_Class( nav->species )->name, name.c_str() ) )
					{
						continue;
					}
					OffMeshConnections &cons = nav->process->con;
					rVec mins, maxs;
					bool haveBounds = false;
					for ( int c = 0; c < cons.offMeshConCount; ++c )
					{
						for ( int v = 0; v < 2; ++v )
						{
							rVec point = rVec::Load( &cons.verts[ c * 6 + v * 3 ] );
							if ( !haveBounds )
							{
								mins = maxs = point;
								haveBounds = true;
							}
							else
							{
								for ( int axis = 0; axis < 3; ++axis )
								{
									mins[ axis ] = std::min( mins[ axis ], point[ axis ] );
									maxs[ axis ] = std::max( maxs[ axis ], point[ axis ] );
								}
							}
						}
					}
					while ( cons.offMeshConCount > 0 )
					{
						cons.delConnection( cons.offMeshConCount - 1 );
					}
					if ( haveBounds && nav->cache && nav->mesh )
					{
						mins[ 1 ] -= 10;
						maxs[ 1 ] += 10;
						dtCompressedTileRef refs[ 32 ];
						int count = 0;
						nav->cache->queryTiles( mins, maxs, refs, &count, 32 );
						for ( int k = 0; k < count; ++k )
						{
							nav->cache->buildNavMeshTile( refs[ k ], nav->mesh );
						}
					}
					++deleted;
					break;
				}
			}
			Print( "Deleted navcons from %d selected meshes (unsaved)", deleted );
			return;
		}
		if ( action == "end" && bulkNavcon.ready )
		{
			int added = 0;
			for ( BulkNavconStart &entry : bulkNavcon.starts )
			{
				OffMeshConnection connection = bulkNavcon.connection;
				connection.start = entry.point;
				if ( !GetPointPointedTo( entry.nav, bulkNavcon.filter, connection.end ) )
				{
					Print( "Skipped %s: endpoint is outside its navmesh", BG_Class( entry.nav->species )->name );
					continue;
				}
				if ( !AddNavcon( entry.nav, bulkNavcon.filter, connection ) )
				{
					Print( "Skipped %s: navcon limit reached", BG_Class( entry.nav->species )->name );
					continue;
				}
				++added;
			}
			Print( "Added navcon to %d selected meshes (unsaved)", added );
			bulkNavcon.starts.clear();
			bulkNavcon.ready = false;
			return;
		}
		Print( "No navcon start is pending" );
	}
};

// return the navcon number and true if the targetPoint is at the navcon start,
// false if it is at the end
// return -1 and an unspecified boolean value if the targetPoint is at neither of them
static std::tuple< int, bool > findClosestNavcon( OffMeshConnections &cons, rVec &targetPoint )
{
	int resultIndex = -1;
	float resultDistanceSquare = std::numeric_limits<float>::max();
	bool resultIsStart = true;
	for ( int i = 0; i < cons.offMeshConCount; i++ )
	{
		int n = i * 6;
		// look at start and end points
		for ( int count = 0; count < 2; count++ )
		{
			rVec navconVertex = rVec::Load( &cons.verts[ n + count * 3 ] );
			float distanceSquare = DistanceSquared( targetPoint, navconVertex );
			if ( distanceSquare <= Square( cons.rad[ i ] ) && distanceSquare < resultDistanceSquare )
			{
				resultIndex = i;
				resultDistanceSquare = distanceSquare;
				resultIsStart = count == 0;
			}
		}
	}
	return std::tie( resultIndex, resultIsStart );
}

class ViewconCmd: public Cmd::StaticCmd
{
public:
	ViewconCmd() : StaticCmd( "viewcon", "display information about a navcon connection (during navedit)" ) {}

	void Run( const Cmd::Args &args ) const override
	{
		if ( args.Argc() != 1 )
		{
			PrintUsage( args, "" );
			return;
		}

		if ( !cmd.enabled )
		{
			return;
		}

		OffMeshConnections &cons = cmd.nav->process->con;
		rVec targetPoint;
		if ( GetPointPointedTo( cmd.nav, cmd.filter, targetPoint ) )
		{
			int i;
			bool isStart;
			std::tie( i, isStart ) = findClosestNavcon( cons, targetPoint );
			if ( i < 0 )
			{
				Print( "no navcon here" );
				return;
			}
			int n = i * 6;
			const char *details = !cons.luaFunctions[ i ].empty()
				? va( ", Lua %s", cons.luaFunctions[ i ].c_str() )
				: cons.flags[ i ] == POLYFLAGS_JETPACK ? ", jetpack" : "";
			Print( "navcon %s^*, from ( %.0f, %.0f, %.0f ) to ( %.0f, %.0f, %.0f ), %s, radius %.0f%s",
			       isStart ? "^2start" : "^3end",
			       cons.verts[ n ], cons.verts[ n + 2 ], cons.verts[ n + 1 ],
			       cons.verts[ n + 3 ], cons.verts[ n + 5 ], cons.verts[ n + 4 ],
			       cons.dirs[ i ] == 0 ? "oneway" : "twoway", cons.rad[ i ], details );
		}
	}
};

class DelconCmd: public Cmd::StaticCmd
{
public:
	DelconCmd() : StaticCmd( "delcon", "delete a navcon connection (during navedit)" ) {}

	void Run( const Cmd::Args &args ) const override
	{
		if ( args.Argc() != 1 )
		{
			PrintUsage( args, "" );
			return;
		}

		if ( !cmd.enabled )
		{
			return;
		}

		OffMeshConnections &cons = cmd.nav->process->con;
		rVec targetPoint;
		if ( GetPointPointedTo( cmd.nav, cmd.filter, targetPoint ) )
		{
			int i;
			bool unused;
			std::tie( i, unused ) = findClosestNavcon( cons, targetPoint );
			
			if ( i < 0 )
			{
				Print( "no navcon here" );
				return;
			}

			int n = i * 6;
			rVec start = rVec::Load( &cons.verts[ n ] );
			rVec end = rVec::Load( &cons.verts[ n + 3 ] );

			cons.delConnection( i );

			rVec boxMins, boxMaxs;
			for ( int k = 0; k < 3; k++ )
			{
				std::tie( boxMins[ k ], boxMaxs[ k ] ) = std::minmax( start[ k ], end[ k ] );
			}

			boxMins[ 1 ] -= 10;
			boxMaxs[ 1 ] += 10;

			// rebuild affected tiles
			dtCompressedTileRef refs[ 32 ];
			int tc = 0;
			cmd.nav->cache->queryTiles( boxMins, boxMaxs, refs, &tc, 32 );

			for ( int k = 0; k < tc; k++ )
			{
				cmd.nav->cache->buildNavMeshTile( refs[ k ], cmd.nav->mesh );
			}
		}
	}
};

class NavtestCmd : public Cmd::StaticCmd
{
public:
	NavtestCmd() : StaticCmd( "navtest", "does something during navedit" ) {}

	void Run( const Cmd::Args &args ) const override
	{
		const char usage[] = "Usage: navtest shownodes/hidenodes/showportals/hideportals/startpath/endpath";

		if ( !cmd.enabled )
		{
			Print( "Can't test navmesh without enabling navedit" );
			return;
		}

		if ( args.Argc() < 2 )
		{
			Print( usage );
			return;
		}

		const char* arg = args.Argv( 1 ).c_str();

		if ( !Q_stricmp( arg, "shownodes" ) )
		{
			cmd.shownodes = true;
		}
		else if ( !Q_stricmp( arg, "hidenodes" ) )
		{
			cmd.shownodes = false;
		}
		else if ( !Q_stricmp( arg, "showportals" ) )
		{
			cmd.showportals = true;
		}
		else if ( !Q_stricmp( arg, "hideportals" ) )
		{
			cmd.showportals = false;
		}
		else if ( !Q_stricmp( arg, "startpath" ) )
		{
			if ( GetPointPointedTo( cmd.nav, cmd.filter, cmd.start ) )
			{
				cmd.validPathStart = true;
			}
			else
			{
				cmd.validPathStart = false;
			}
		}
		else if ( !Q_stricmp( arg, "endpath" ) )
		{
			rVec end;
			if ( GetPointPointedTo( cmd.nav, cmd.filter, end ) && cmd.validPathStart )
			{
				dtPolyRef startRef;
				dtPolyRef endRef;
				const int maxPath = 512;
				int npath;
				dtPolyRef path[ maxPath ];
				rVec nearPoint;
				rVec extents( 300, 300, 300 );

				cmd.nav->query->findNearestPoly( cmd.start, extents, &cmd.filter, &startRef, nearPoint );
				cmd.nav->query->findNearestPoly( end, extents, &cmd.filter, &endRef, nearPoint );

				cmd.nav->query->findPath( startRef, endRef, cmd.start, end, &cmd.filter, path, &npath, maxPath );
			}
		}
		else
		{
			Print( usage );
		}
	}
};

void BotRegisterNavEdit()
{
	if ( level.inClient )
	{
		static struct {
			NaveditCmd navedit;
			AddconCmd addcon;
			NavconUiCmd navconui;
			ViewconCmd viewcon;
			DelconCmd delcon;
			NavtestCmd navtest;
		} commandRegistration;
	}
}

void NavEditShutdown()
{
	if ( cmd.enabled )
	{
		Cvar::SetValue( "r_debugSurface", "0" );
	}

	cmd = {};
}
