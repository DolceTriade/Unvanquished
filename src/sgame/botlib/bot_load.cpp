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

#include "DetourAssert.h"
#include "RecastAssert.h"

#include "sgame/sg_local.h"
#include "bot_local.h"
#include "sgame/sg_bot_local.h"
#include "sgame/lua/BotBehavior.h"

#include <algorithm>

static const char* NAVCON_HEADER_PREFIX = "navcon";
static const int NAVCON_VERSION = 3;

static Cvar::Range<Cvar::Cvar<int>> g_bot_maxNavNodes(
	"g_bot_maxNavNodes", "maximum number of nodes in a bot's path", Cvar::NONE, 4096, 4, 65535);

int numNavData = 0;
NavData_t BotNavData[ MAX_NAV_DATA ];

LinearAllocator alloc( 1024 * 1024 * 16 );
FastLZCompressor comp;

// Recast uses NDEBUG to determine whether assertions are enabled.
// Make sure this is in sync with DEBUG_BUILD
#if defined(DEBUG_BUILD) != !defined(NDEBUG)
#error
#endif

#ifdef DEBUG_BUILD
static void FailAssertion(const char* expression, const char* file, int line)
{
	DAEMON_ASSERT_CALLSITE_HELPER(
		file, "Detour assert", line, , , false, Str::Format("\"%s\" is false", expression));
}
#endif

void BotAssertionInit()
{
#ifdef DEBUG_BUILD
	dtAssertFailSetCustom( FailAssertion );
	rcAssertFailSetCustom( FailAssertion );
#endif
}

void BotSaveOffMeshConnections( NavData_t *nav )
{
	fileHandle_t f = 0;

	std::string mapname = Cvar::GetValue( "mapname" );
	std::string filePath =
		Str::Format( "maps/%s-%s.navcon", mapname, BG_Class( nav->species )->name );
	trap_FS_FOpenFile( filePath.c_str(), &f, fsMode_t::FS_WRITE);

	if ( !f )
	{
		Log::Warn( "Failed to open navcon file %f", filePath );
		return;
	}

	Log::Debug("Saving format version %d navcon file %s", NAVCON_VERSION, filePath );

	int conCount = nav->process->con.offMeshConCount;
	char *s = va( "%s %d\n", NAVCON_HEADER_PREFIX, NAVCON_VERSION );

	trap_FS_Write( s, strlen( s ), f );

	for ( int n = 0; n < conCount; n++ )
	{
		s = va( "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %d %d %d%s%s\n",
			nav->process->con.verts[ ( 6 * n ) + 0 ],
			nav->process->con.verts[ ( 6 * n ) + 1 ],
			nav->process->con.verts[ ( 6 * n ) + 2 ],
			nav->process->con.verts[ ( 6 * n ) + 3 ],
			nav->process->con.verts[ ( 6 * n ) + 4 ],
			nav->process->con.verts[ ( 6 * n ) + 5 ],
			nav->process->con.rad[ n ],
			nav->process->con.flags[ n ],
			nav->process->con.areas[ n ],
			nav->process->con.dirs[ n ],
			nav->process->con.luaFunctions[ n ].empty() ? "" : " ",
			nav->process->con.luaFunctions[ n ].c_str() );

		trap_FS_Write( s, strlen( s ), f );
	}

	trap_FS_FCloseFile( f );

	Log::Debug( "Saved %d connections to navcon file %s", conCount, filePath );
}

static void BotLoadOffMeshConnections( const char *species, OffMeshConnections &con )
{
	con.offMeshConCount = 0;

	fileHandle_t f = 0;

	std::string mapname = Cvar::GetValue("mapname");
	std::string filePath = Str::Format( "maps/%s-%s.navcon", mapname, species );
	int len = BG_FOpenGameOrPakPath( filePath, f );

	if ( !f )
	{
		Log::Debug("Failed to load \"maps/%s-%s.navcon\"", mapname.c_str(), species );
		return;
	}

	int version;
	trap_FS_Read( &version, sizeof( version ), f );

	version = LittleLong( version );

	Log::Debug("Loading format version %d navcon file %s", version, filePath );
	// Old binary format.
	if ( version == 2 )
	{
		int conCount;
		trap_FS_Read( &conCount, sizeof( conCount ), f );

		conCount = LittleLong( conCount );

		if ( conCount > con.MAX_CON )
		{
			Log::Warn( "Too many connections in navcon file %s", filePath );
			trap_FS_FCloseFile( f );
			return;
		}

		con.offMeshConCount = conCount;

		trap_FS_Read( con.verts, sizeof( float ) * 6 * conCount, f );
		SwapArray( con.verts, conCount * 6 );

		trap_FS_Read( con.rad, sizeof( float ) * conCount, f );
		SwapArray( con.rad, conCount );

		trap_FS_Read( con.flags, sizeof( unsigned short ) * conCount, f );
		SwapArray( con.flags, conCount );

		trap_FS_Read( con.areas, sizeof( unsigned char ) * conCount, f );
		trap_FS_Read( con.dirs, sizeof( unsigned char ) * conCount, f );

		// userids is loaded but unused.
		trap_FS_Read( con.userids, sizeof( unsigned int ) * conCount, f );
		SwapArray( con.userids, conCount );

		Log::Debug( "Loaded %d connections from navcon file %s", conCount, filePath );
		trap_FS_FCloseFile( f );

		return;
	}

	// Seek to the beginning of the file.
	trap_FS_Seek( f, 0, fsOrigin_t::FS_SEEK_SET );

	// New text format.
	char *navcon = (char*) BG_Alloc( len + 1 );

	trap_FS_Read( navcon, len, f );
	trap_FS_FCloseFile( f );
	navcon[ len ] = '\0';

	int lineLength = strcspn( navcon, "\n" );

	// Do not read numbers from the next line with sscanf;
	navcon[ lineLength ] = '\0';

	if ( strncmp( navcon, NAVCON_HEADER_PREFIX, strlen( NAVCON_HEADER_PREFIX ) ) != 0 )
	{
		Log::Warn( "Unknown format for navcon file %s", filePath );
		return;
	}

	// The dummy is used to detect when there are more fields than needed.
	char dummy;

	int scanned = sscanf( navcon, va( "%s %%d %%c", NAVCON_HEADER_PREFIX ), &version, &dummy );

	if ( scanned != 1 )
	{
		if ( scanned > 1 )
		{
			Log::Warn( "Malformed navcon header, extra field after format version in navcon file %s: %s", filePath, navcon );
			return;
		}

		Log::Warn( "Missing format version for navcon file %s", filePath );
		return;
	}

	if ( version != NAVCON_VERSION )
	{
		if ( version == 2 )
		{
			Log::Warn("Format version %d should not be a text format for navcon file %s", version, filePath );
			return;
		}

		Log::Warn("Unknown format version %d for navcon file %s", version, filePath );
		return;
	}

	con.offMeshConCount = 0;

	for( int pos = lineLength + 1, entry = 0; pos < len; pos += lineLength + 1, entry++ )
	{
		lineLength = strcspn( navcon + pos, "\n" );

		// Do not read numbers from the next line with sscanf;
		navcon[ pos + lineLength ] = '\0';

		if ( con.offMeshConCount >= con.MAX_CON )
		{
			Log::Warn( "Too many connections in navcon file %s", filePath );
			break;
		}

		char *line = navcon + pos;

		scanned = sscanf( line, "%f %f %f %f %f %f %f %hu %hhu %hhu %c",
			&con.verts[ ( 6 * con.offMeshConCount ) + 0 ],
			&con.verts[ ( 6 * con.offMeshConCount ) + 1 ],
			&con.verts[ ( 6 * con.offMeshConCount ) + 2 ],
			&con.verts[ ( 6 * con.offMeshConCount ) + 3 ],
			&con.verts[ ( 6 * con.offMeshConCount ) + 4 ],
			&con.verts[ ( 6 * con.offMeshConCount ) + 5 ],
			&con.rad[ con.offMeshConCount ],
			&con.flags[ con.offMeshConCount ],
			&con.areas[ con.offMeshConCount ],
			&con.dirs[ con.offMeshConCount ],
			&dummy );

		if ( scanned == 10 )
		{
			con.luaFunctions[ con.offMeshConCount ].clear();
		}
		else if ( scanned == 11 )
		{
			// Read the optional handler after the ten legacy numeric fields.
			char handler[ 64 ];
			scanned = sscanf( line, "%*f %*f %*f %*f %*f %*f %*f %*hu %*hhu %*hhu %63s %c",
				handler, &dummy );
			if ( scanned != 1 )
			{
				Log::Warn( "Malformed Lua handler in navcon entry %d in %s", entry, filePath );
				continue;
			}
			con.luaFunctions[ con.offMeshConCount ] = handler;
		}
		else
		{
			if ( scanned > 10 )
			{
				Log::Warn( "Malformed navcon entry %d in navcon file %s, more than %d fields: %s", entry, filePath, 10, line );
			}
			else
			{
				Log::Warn( "Malformed navcon entry %d in navcon file %s, %d numbers instead of %d: %s", entry, filePath, scanned, 10, line );
			}
			// Read next entry in place.
			continue;
		}

		con.userids[ con.offMeshConCount ] = !con.luaFunctions[ con.offMeshConCount ].empty()
			? static_cast<unsigned int>( con.offMeshConCount + 1 ) : 0U;
		if ( !con.luaFunctions[ con.offMeshConCount ].empty() )
		{
			con.flags[ con.offMeshConCount ] |= POLYFLAGS_LUA;
		}
		con.offMeshConCount++;
	}

	Log::Notice( "Loaded %d connections from navcon file %s", con.offMeshConCount, filePath );

	BG_Free( navcon );
	return;
}

// Returns UNINITIALIZED (if cache is invalidated),
// LOAD_FAILED (for cached failure or internal error), or LOADED
static void WarnUnlinkedNavcons( const NavData_t &nav, const char *species )
{
	const auto &authored = nav.process->con;
	if ( !authored.offMeshConCount )
	{
		return;
	}

	const dtNavMesh &mesh = *nav.mesh;
	const std::string map = Cvar::GetValue( "mapname" );
	for ( int i = 0; i < authored.offMeshConCount; ++i )
	{
		const float *start = authored.verts + i * 6;
		const float *end = start + 3;
		int x, y;
		mesh.calcTileLoc( start, &x, &y );
		const dtMeshTile *tiles[ 32 ];
		const int count = mesh.getTilesAt( x, y, tiles, 32 );

		// Check the actual Detour links after all tiles have been built.
		// A nearby polygon alone does not guarantee Detour can attach to it.
		bool entered = false;
		bool exited = false;
		bool connected = false;
		for ( int t = 0; t < count && !connected; ++t )
		{
			const dtMeshTile &tile = *tiles[ t ];
			for ( int j = 0; j < tile.header->offMeshConCount; ++j )
			{
				const dtOffMeshConnection &con = tile.offMeshCons[ j ];
				if ( con.rad != authored.rad[ i ] || !std::equal( start, end + 3, con.pos ) )
				{
					continue;
				}

				bool entry = false;
				bool exit = false;
				const dtPoly &poly = tile.polys[ con.poly ];
				for ( unsigned link = poly.firstLink; link != DT_NULL_LINK; link = tile.links[ link ].next )
				{
					const dtLink &edge = tile.links[ link ];
					if ( mesh.isValidPolyRef( edge.ref ) )
					{
						entry |= edge.edge == 0;
						exit |= edge.edge == 1;
					}
				}
				entered |= entry;
				exited |= exit;
				connected |= entry && exit;
			}
		}
		if ( !connected )
		{
			Log::Warn( "maps/%s-%s.navcon: %.1f %.1f %.1f -> %.1f %.1f %.1f: no fully linked connection (entrance %s, exit %s)",
			           map, species, start[ 0 ], start[ 2 ], start[ 1 ],
			           end[ 0 ], end[ 2 ], end[ 1 ],
			           entered ? "attached" : "missing polygon", exited ? "attached" : "missing polygon" );
		}
	}
}

static navMeshStatus_t BotLoadNavMesh( int f, const NavgenConfig &config, const char *species, NavData_t &nav )
{
	constexpr auto internalErrorStatus = navMeshStatus_t::LOAD_FAILED;

	NavMeshSetHeader header;
	std::string error = GetNavmeshHeader( f, config, header, Cvar::GetValue( "mapname" ) );
	if ( !error.empty() )
	{
		Log::Warn( "Loading navmesh for %s failed: %s", species, error );
		trap_FS_FCloseFile( f );
		return navMeshStatus_t::UNINITIALIZED;
	}
	else if ( header.numTiles < 0 )
	{
		char errorBuf[256] = {};
		trap_FS_Read( errorBuf, sizeof(errorBuf) - 1, f );
		Log::Warn( "Can't load navmesh for %s: Cached navmesh generation failure (%s)", species, errorBuf );
		trap_FS_FCloseFile( f );
		return navMeshStatus_t::LOAD_FAILED;
	}

	nav.process = Util::make_unique<NavconMeshProcess>();
	BotLoadOffMeshConnections( species, nav.process->con );

	nav.mesh = dtAllocNavMesh();

	if ( !nav.mesh )
	{
		Log::Warn("Unable to allocate nav mesh" );
		trap_FS_FCloseFile( f );
		return internalErrorStatus;
	}

	dtStatus status = nav.mesh->init( &header.params );

	if ( dtStatusFailed( status ) )
	{
		Log::Warn("Could not init navmesh" );
		trap_FS_FCloseFile( f );
		return internalErrorStatus;
	}

	nav.cache = dtAllocTileCache();

	if ( !nav.cache )
	{
		Log::Warn("Could not allocate tile cache" );
		trap_FS_FCloseFile( f );
		return internalErrorStatus;
	}

	status = nav.cache->init( &header.cacheParams, &alloc, &comp, nav.process.get() );

	if ( dtStatusFailed( status ) )
	{
		Log::Warn("Could not init tile cache" );
		trap_FS_FCloseFile( f );
		return internalErrorStatus;
	}

	for ( int i = 0; i < header.numTiles; i++ )
	{
		NavMeshTileHeader tileHeader;

		trap_FS_Read( &tileHeader, sizeof( tileHeader ), f );

		SwapNavMeshTileHeader( tileHeader );

		if ( !tileHeader.tileRef || !tileHeader.dataSize )
		{
			Log::Warn("Null Tile in navmesh" );
			trap_FS_FCloseFile( f );
			return navMeshStatus_t::UNINITIALIZED;
		}

		unsigned char *data = ( unsigned char * ) dtAlloc( tileHeader.dataSize, DT_ALLOC_PERM );

		if ( !data )
		{
			Log::Warn("Failed to allocate memory for tile data" );
			trap_FS_FCloseFile( f );
			return internalErrorStatus;
		}

		memset( data, 0, tileHeader.dataSize );

		trap_FS_Read( data, tileHeader.dataSize, f );

		if ( LittleLong( 1 ) != 1 )
		{
			dtTileCacheHeaderSwapEndian( data, tileHeader.dataSize );
		}

		dtCompressedTileRef tile = 0;
		status = nav.cache->addTile( data, tileHeader.dataSize, DT_TILE_FREE_DATA, &tile );

		if ( dtStatusFailed( status ) )
		{
			Log::Warn("Failed to add tile to navmesh" );
			dtFree( data );
			trap_FS_FCloseFile( f );
			return internalErrorStatus;
		}

		if ( tile )
		{
			status = nav.cache->buildNavMeshTile( tile, nav.mesh );
			if ( dtStatusFailed( status ) )
			{
				Log::Warn( "Failed to build navmesh tile for %s", species );
				trap_FS_FCloseFile( f );
				return internalErrorStatus;
			}
		}
	}

	WarnUnlinkedNavcons( nav, species );
	trap_FS_FCloseFile( f );
	return navMeshStatus_t::LOADED;
}

static void FreeNavMesh( NavData_t &nav )
{
	if ( nav.query )
	{
		dtFreeNavMeshQuery( nav.query );
	}
	if ( nav.cache )
	{
		dtFreeTileCache( nav.cache );
	}
	if ( nav.mesh )
	{
		dtFreeNavMesh( nav.mesh );
	}
	nav.query = nullptr;
	nav.cache = nullptr;
	nav.mesh = nullptr;
	nav.process.reset();
}

void G_BotShutdownNav()
{
	BotResetTrafficSnapshots();
	for ( int i = 0; i < numNavData; i++ )
	{
		NavData_t *nav = &BotNavData[ i ];

		FreeNavMesh( *nav );
		nav->species = PCL_NONE;
	}

	NavEditShutdown();
	numNavData = 0;
}

static navMeshStatus_t LoadNavData( const NavgenConfig &config, class_t species, NavData_t &nav )
{
	int f;
	std::string mapname = Cvar::GetValue( "mapname" );
	std::string filePath = NavmeshFilename( mapname, species );
	BG_FOpenGameOrPakPath( filePath, f );

	if ( !f )
	{
		return navMeshStatus_t::UNINITIALIZED;
	}

	Log::Notice( " loading navigation mesh file '%s'...", filePath );

	const char *speciesName = BG_Class( species )->name;
	navMeshStatus_t loadStatus = BotLoadNavMesh( f, config, speciesName, nav );
	if ( loadStatus != navMeshStatus_t::LOADED )
	{
		FreeNavMesh( nav );
		return loadStatus;
	}

	nav.species = species;
	nav.query = dtAllocNavMeshQuery();

	if ( !nav.query )
	{
		FreeNavMesh( nav );
		Log::Notice(
			"Could not allocate Detour Navigation Mesh Query for navmesh %s", speciesName );
		return navMeshStatus_t::LOAD_FAILED;
	}

	if ( dtStatusFailed( nav.query->init( nav.mesh, g_bot_maxNavNodes.Get() ) ) )
	{
		FreeNavMesh( nav );
		Log::Notice( "Could not init Detour Navigation Mesh Query for navmesh %s", speciesName );
		return navMeshStatus_t::LOAD_FAILED;
	}

	return navMeshStatus_t::LOADED;
}

navMeshStatus_t G_BotSetupNav( const NavgenConfig &config, class_t species )
{
	if ( numNavData == MAX_NAV_DATA )
	{
		Log::Warn( "maximum number of navigation meshes exceeded" );
		return navMeshStatus_t::LOAD_FAILED;
	}

	NavData_t &nav = BotNavData[numNavData];
	auto status = LoadNavData( config, species, nav );
	if ( status == navMeshStatus_t::LOADED )
	{
		++numNavData;
	}
	return status;
}

bool G_BotReloadGeneratedNavmeshes( const std::bitset<PCL_NUM_CLASSES> &classes )
{
	if ( navMeshLoaded != navMeshStatus_t::LOADED || classes.none() )
	{
		return true;
	}

	const NavgenConfigs configs = ReadNavgenConfigs( Cvar::GetValue( "mapname" ) );
	bool success = true;
	bool changed = false;
	for ( int i = 0; i < numNavData; ++i )
	{
		NavData_t &nav = BotNavData[i];
		if ( !classes.test( nav.species ) )
		{
			continue;
		}

		NavData_t replacement{};
		if ( LoadNavData( configs[nav.species], nav.species, replacement )
		        != navMeshStatus_t::LOADED || !BotRestoreNavObstacles( replacement, i ) )
		{
			FreeNavMesh( replacement );
			Log::Warn( "Could not reload navmesh for %s; keeping the live mesh", BG_Class( nav.species )->name );
			success = false;
			continue;
		}

		// The cache retains its processor pointer when ownership moves.
		std::swap( nav, replacement );
		FreeNavMesh( replacement );
		changed = true;

		for ( int client = 0; client < level.maxclients; ++client )
		{
			gentity_t &ent = g_entities[client];
			if ( agents[client].nav != &nav || !ent.inuse || !ent.botMind || !ent.client
			  || !ent.client->pers.isBot || ent.client->ps.stats[STAT_CLASS] == PCL_NONE )
			{
				continue;
			}

			G_BotSetNavMesh( &ent );
			ent.botMind->clearNav();
			Lua::ResetNavconHandler( client );
		}
		Log::Notice( "Reloaded live navmesh for %s", BG_Class( nav.species )->name );
	}
	if ( changed )
	{
		BotResetTrafficSnapshots();
	}
	return success;
}
