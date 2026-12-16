/*
===========================================================================

Unvanquished GPL Source Code
Copyright (C) 2024 Unvanquished Developers

This file is part of the Unvanquished GPL Source Code (Unvanquished Source Code).

Unvanquished Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Unvanquished Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Unvanquished Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Unvanquished Source Code is also subject to certain additional terms.
You should have received a copy of these additional terms immediately following the
terms and conditions of the GNU General Public License which accompanied the Unvanquished
Source Code.  If not, please request a copy in writing from id Software at the address
below.

If you have questions concerning this license or the applicable additional terms, you
may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville,
Maryland 20850 USA.

===========================================================================
*/

#include "sgame/lua/Client.h"

#include "sgame/sg_local.h"

#include "sgame/CBSE.h"
#include "sgame/Entities.h"
#include "shared/CommonProxies.h"
#include "shared/lua/LuaLib.h"

#include <cmath>

using Shared::Lua::LuaLib;
using Shared::Lua::RegType;

/// Handle interactions with Players.
// @module client

namespace Lua {
namespace {

#define GET_FUNC( var, func )                                   \
	static int Get##var( lua_State* L )                         \
	{                                                           \
		Client* c = LuaLib<Client>::check( L, 1 );              \
		if ( !c || !c->ent || !c->ent->client )                 \
		{                                                       \
			Log::Warn( "trying to access stale client info!" ); \
			return 0;                                           \
		}                                                       \
		func;                                                   \
		return 1;                                               \
	}
/// Whether a client is fully connected (vs connecting to the server and loading the map...).
// @tfield bool connected Read only.
// @within Client
GET_FUNC( connected,
          lua_pushboolean( L, c->ent->client->pers.connected == clientConnected_t::CON_CONNECTED ) )
/// The client's full unescaped name.
// @tfield string name Read/Write.
// @within Client
GET_FUNC( name, lua_pushstring( L, c->ent->client->pers.netname ) )
/// The client's persistent unique identifier.
// @tfield string guid Read only.
// @within Client
GET_FUNC( guid, lua_pushstring( L, c->ent->client->pers.guid ) )
/// The client's credits. Only writable for humans.
// @tfield integer credits Read/Write.
// @within Client
GET_FUNC( credits, lua_pushinteger( L, c->ent->client->pers.credit ) )
/// The client's evos. Only writable for aliens.
// @tfield number evos Read/Write.
// @within Client
GET_FUNC( evos,
          lua_pushnumber( L,
                          c->ent->client->pers.credit / static_cast<double>( CREDITS_PER_EVO ) ) )
/// The client's weapon.
// @tfield string evos Read only.
// @within Client
GET_FUNC( weapon, lua_pushstring( L, BG_Weapon( c->ent->client->ps.stats[ STAT_WEAPON ] )->name ) )
/// Current ammo in the active weapon.
// @tfield integer ammo Read only.
// @within Client
GET_FUNC( ammo, lua_pushinteger( L, c->ent->client->ps.ammo ) )
/// Current spare clips in the active weapon.
// @tfield integer clips Read only.
// @within Client
GET_FUNC( clips, lua_pushinteger( L, c->ent->client->ps.clips ) )
/// The client's health.
// @tfield number health Read/Write.
// @within Client
GET_FUNC( health,
          lua_pushnumber( L,
                          Entities::HasHealthComponent( c->ent ) ? Entities::HealthOf( c->ent )
                                                                 : 0 ) )
/// The client's class.
// @tfield string class Read only.
// @within Client
GET_FUNC( class, lua_pushstring( L, BG_Class( c->ent->client->ps.stats[ STAT_CLASS ] )->name ) )
/// The client's stamina. Only applicable for humans.
// @tfield integer stamina Read/Write.
// @within Client
GET_FUNC( stamina, lua_pushinteger( L, c->ent->client->ps.stats[ STAT_STAMINA ] ) )
/// The client's view angles. Array of floats starting at index 1.
// @tfield array viewangles Read/Write.
// @within Client
GET_FUNC( viewangles, Shared::Lua::PushVec3( L, c->ent->client->ps.viewangles ) )
/// The client's up direction, including while wallwalking. Array of floats starting at index 1.
// @tfield array normal Read only.
// @within Client
GET_FUNC( normal,
          vec3_t normal;
          BG_GetClientNormal( &c->ent->client->ps, normal );
          Shared::Lua::PushVec3( L, normal ) )
/// Raw pm_flags from playerState_t.
// @tfield integer pm_flags Read only.
// @within Client
GET_FUNC( pm_flags, lua_pushinteger( L, c->ent->client->ps.pm_flags ) )
/// The client's score.
// @tfield integer score Read only.
// @within Client
GET_FUNC( score, lua_pushinteger( L, c->ent->client->pers.namelog->score ) )
/// Make the client invulnerable. The client cannot take any damage.
// @tfield bool god Read/Write.
// @within Client
GET_FUNC( god, lua_pushboolean( L, c->ent->flags& FL_GODMODE ) )
/// Make the client untargetable by buildables.
// @tfield bool notarget Read/Write.
// @within Client
GET_FUNC( notarget, lua_pushboolean( L, c->ent->flags& FL_NOTARGET ) )
/// Admin level of the client.
// @tfield integer Read only.
// @within Client
GET_FUNC( admin_level, lua_pushinteger( L, G_admin_admin_level( c->ent ) ) )
/// Damage multiplier applied when this client deals damage.
// @tfield number damage_dealt_multiplier Read/Write.
// @within Client
GET_FUNC( damage_dealt_multiplier, lua_pushnumber( L, c->ent->client->pers.damageDealtMultiplier ) )
/// Damage multiplier applied when this client receives damage.
// @tfield number damage_received_multiplier Read/Write.
// @within Client
GET_FUNC( damage_received_multiplier, lua_pushnumber( L, c->ent->client->pers.damageReceivedMultiplier ) )
/// Movement speed multiplier for this client while alive.
// @tfield number speed_multiplier Read/Write.
// @within Client
GET_FUNC( speed_multiplier, lua_pushnumber( L, c->ent->client->pers.speedMultiplier ) )
/// Ignore self-inflicted damage on this client.
// @tfield bool ignore_self_damage Read/Write.
// @within Client
GET_FUNC( ignore_self_damage, lua_pushboolean( L, c->ent->client->pers.ignoreSelfDamage ) )

/// The client's name without color codes or other escapes or emoticon. Useful for programatic comparisons.
// @tfield string clean_name Read only.
// @within Client
static int Getclean_name( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}
	char cleanName[ MAX_NAME_LENGTH ] = { 0 };
	G_SanitiseString( c->ent->client->pers.netname, cleanName, sizeof( cleanName ) );
	lua_pushstring( L, cleanName );
	return 1;
}

/// Kill the client instantly.
// @function kill
// @usage client:kill()
// @within Client
int Methodkill( lua_State* /*L*/, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}
	HealthComponent* health = c->ent->entity->Get<HealthComponent>();
	if ( !health || !health->Alive() ) return 0;
	Entities::Kill( c->ent, MOD_SUICIDE );
	return 0;
}

/// Teleport the client to a location.
// @function teleport
// @tparam array location An array of floats starting at index 1.
// @usage client:teleport({3892, 2, 48})
// @within Client
int Methodteleport( lua_State* L, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}
	vec3_t origin = {};
	vec3_t angles = { 0, 0, 0 };
	if ( !Shared::Lua::CheckVec3( L, 1, origin ) )
	{
		return 0;
	}
	origin[ 2 ] -= c->ent->client->ps.viewheight;
	G_TeleportPlayer( c->ent, VEC2GLM( origin ), VEC2GLM( angles ), 0 );
	return 0;
}

/// Execute a game command as if the client had sent it themself.
// @function cmd
// @tparam string cmd The command string.
// @usage client:cmd('buy rifle')
// @within Client
int Methodcommand( lua_State* L, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}
	const char* cmd = luaL_checkstring( L, 1 );
	Cmd::PushArgs( cmd );
	ClientCommand( c->ent->num() );
	Cmd::PopArgs();
	return 0;
}

/// Force this client to have this weapon.
// If the client has another weapon, it will be removed.
// @tparam string weapon The weapon to force
// @usage client:forceweapon('rifle')
// @within Client
int Methodforceweapon( lua_State* L, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}

	const char* weaponName = luaL_checkstring( L, 1 );
	const weaponAttributes_t* weapon = BG_WeaponByName( weaponName );
	if ( weapon->number == 0 )
	{
		Log::Warn( "invalid weapon: %s", weaponName );
		return 0;
	}

	c->ent->client->ps.stats[ STAT_WEAPON ] = weapon->number;
	G_GiveMaxAmmo( c->ent );
	G_ForceWeaponChange( c->ent, weapon->number );

	return 0;
}

/// Force this client to be on the specified team.
// If the client has another weapon, it will be removed.
// @tparam string team The team to force (alien, human, spectators)
// @usage client:forceteam('aliens')
// @within Client
int Methodforceteam( lua_State* L, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}
	std::string teamStr = Str::ToLower( luaL_checkstring( L, 1 ) );
	if ( teamStr.empty() )
	{
		Log::Warn( "team cannot be empty" );
		return 0;
	}

	team_t team = TEAM_NONE;
	switch ( teamStr[0] )
	{
		case 'a':
			team = TEAM_ALIENS;
			break;
		case 'h':
			team = TEAM_HUMANS;
			break;
		case 's':
			team = TEAM_NONE;
			break;
		default:
			Log::Warn( "invalid team: %s", teamStr );
			return 0;
	}
	G_ChangeTeam( c->ent, team );
	return 0;
}

/// Check if the client has the given admin flag.
// If the client is allowed the action of the flag, the
// @tparam string flag The flag to check for. Either the command name or a flag from sg_admin.h.
// @treturn boolean | nil Returns true if the flag is allowed and false otherwise. Returns nil on error.
// @usage client:haspermission('bot')
// @within Client
int Methodhaspermission( lua_State* L, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}

	const char* flag = luaL_checkstring( L, 1 );
	lua_pushboolean( L, G_admin_permission( c->ent, flag ) );
	return 1;
}

/// Check if the client has the given upgrade in inventory.
// @tparam string upgrade The upgrade name, e.g. "medkit", "gren", or "firebomb".
// @treturn boolean Returns true if the upgrade is in inventory.
// @usage client:hasUpgrade('medkit')
// @within Client
int MethodhasUpgrade( lua_State* L, Client* c )
{
	if ( !c || !c->ent || !c->ent->client )
	{
		Log::Warn( "trying to access stale client info!" );
		return 0;
	}

	const char* upgradeName = luaL_checkstring( L, 1 );
	const upgradeAttributes_t* upgrade = BG_UpgradeByName( upgradeName );
	if ( !upgrade || upgrade->number <= UP_NONE || upgrade->number >= UP_NUM_UPGRADES )
	{
		lua_pushboolean( L, false );
		return 1;
	}

	lua_pushboolean( L, BG_InventoryContainsUpgrade( upgrade->number, c->ent->client->ps.stats ) );
	return 1;
}

int Setname( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	if ( !lua_isstring( L, 2 ) )
	{
		Log::Warn( "Lua client.setname expected string." );
	}
	const char* newName = luaL_checkstring( L, 2 );
	if ( !newName ) return 0;
	char err[ MAX_STRING_CHARS ] = {};
	if ( !G_admin_name_check( c->ent, newName, err, sizeof( err ) ) )
	{
		Log::Warn( "error changing name: %s", err );
		return 0;
	}
	char userinfo[ MAX_INFO_STRING ];
	int pid = c->ent->client - level.clients;
	trap_GetUserinfo( pid, userinfo, sizeof( userinfo ) );
	Info_SetValueForKey( userinfo, "name", newName, false );
	trap_SetUserinfo( pid, userinfo );
	ClientUserinfoChanged( pid, true );
	return 0;
}

int Setcredits( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	if ( c->ent->client->pers.team != TEAM_HUMANS )
	{
		Log::Warn( "Cannot add credits to non-human team member." );
	}
	if ( !lua_isnumber( L, 2 ) )
	{
		Log::Warn( "Lua client.setcredits expected number." );
	}
	c->ent->client->pers.credit = luaL_checknumber( L, 2 );

	return 0;
}

int Setevos( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	if ( c->ent->client->pers.team != TEAM_ALIENS )
	{
		Log::Warn( "Cannot add evos to non-alien team member." );
	}
	if ( !lua_isnumber( L, 2 ) )
	{
		Log::Warn( "Lua client.setevos expected number." );
	}
	c->ent->client->pers.credit = luaL_checknumber( L, 2 ) * CREDITS_PER_EVO;

	return 0;
}

int Sethealth( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	if ( !lua_isnumber( L, 2 ) )
	{
		Log::Warn( "Lua client.sethealth expected number." );
	}

	HealthComponent* health = c->ent->entity->Get<HealthComponent>();
	if ( !health || !health->Alive() ) return 0;
	health->SetHealth( luaL_checknumber( L, 2 ) );
	return 0;
}

int Setstamina( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	if ( c->ent->client->pers.team != TEAM_HUMANS )
	{
		Log::Warn( "Cannot add stamina to non-human team member." );
	}
	if ( !lua_isnumber( L, 2 ) )
	{
		Log::Warn( "Lua client.setstamina expected number." );
	}

	c->ent->client->ps.stats[ STAT_STAMINA ] = luaL_checkinteger( L, 2 );
	return 0;
}

int Setviewangles( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c || !c->ent || !c->ent->client ) return 0;
	if ( !lua_istable( L, 2 ) )
	{
		Log::Warn( "Lua client.setviewangles expected vec3 table." );
		return 0;
	}

	vec3_t angles;
	Shared::Lua::CheckVec3( L, 2, angles );
	VectorCopy( angles, c->ent->client->ps.viewangles );
	G_SetClientViewAngle( c->ent, angles );
	return 0;
}

int Setgod( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	bool god = lua_toboolean( L, 2 );
	if ( god )
	{
		c->ent->flags |= FL_GODMODE;
	}
	else
	{
		c->ent->flags &= ~FL_GODMODE;
	}
	return 0;
}

int Setnotarget( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;
	bool notarget = lua_toboolean( L, 2 );
	if ( notarget )
	{
		c->ent->flags |= FL_NOTARGET;
	}
	else
	{
		c->ent->flags &= ~FL_NOTARGET;
	}
	return 0;
}

static bool CheckMultiplierValue( lua_State* L, const char* name, float& value )
{
	if ( !lua_isnumber( L, 2 ) )
	{
		Log::Warn( "Lua client.%s expected number.", name );
		return false;
	}

	value = luaL_checknumber( L, 2 );
	if ( !std::isfinite( value ) || value < 0.0f )
	{
		Log::Warn( "Lua client.%s expected finite number >= 0.", name );
		return false;
	}

	return true;
}

int Setdamage_dealt_multiplier( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;

	float value;
	if ( !CheckMultiplierValue( L, "damage_dealt_multiplier", value ) ) return 0;

	c->ent->client->pers.damageDealtMultiplier = value;
	return 0;
}

int Setdamage_received_multiplier( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;

	float value;
	if ( !CheckMultiplierValue( L, "damage_received_multiplier", value ) ) return 0;

	c->ent->client->pers.damageReceivedMultiplier = value;
	return 0;
}

int Setspeed_multiplier( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;

	float value;
	if ( !CheckMultiplierValue( L, "speed_multiplier", value ) ) return 0;

	c->ent->client->pers.speedMultiplier = value;
	return 0;
}

int Setignore_self_damage( lua_State* L )
{
	Client* c = LuaLib<Client>::check( L, 1 );
	if ( !c ) return 0;

	c->ent->client->pers.ignoreSelfDamage = lua_toboolean( L, 2 );
	return 0;
}

}  // namespace

RegType<::Lua::Client> ClientMethods[] = {
	{ "kill", Methodkill },
	{ "teleport", Methodteleport },
	{ "cmd", Methodcommand },
	{ "forceweapon", Methodforceweapon },
	{ "forceteam", Methodforceteam },
	{ "haspermission", Methodhaspermission},
	{ "hasUpgrade", MethodhasUpgrade },

	{ nullptr, nullptr },
};

#define GETTER( name )   \
	{                    \
		#name, Get##name \
	}

luaL_Reg ClientGetters[] = {
	GETTER( connected ),
	GETTER( name ),
	GETTER( guid ),
	GETTER( clean_name ),
	GETTER( credits ),
	GETTER( evos ),
	GETTER( weapon ),
	GETTER( ammo ),
	GETTER( clips ),
	GETTER( health ),
	GETTER( class ),
	GETTER( stamina ),
	GETTER( viewangles ),
	GETTER( normal ),
	GETTER( pm_flags ),
	GETTER( score ),
	GETTER( god ),
	GETTER( notarget ),
	GETTER( admin_level ),
	GETTER( damage_dealt_multiplier ),
	GETTER( damage_received_multiplier ),
	GETTER( speed_multiplier ),
	GETTER( ignore_self_damage ),

	{ nullptr, nullptr },
};

#define SETTER( name )   \
	{                    \
		#name, Set##name \
	}

luaL_Reg ClientSetters[] = {
	SETTER( name ),
	SETTER( credits ),
	SETTER( evos ),
	SETTER( health ),
	SETTER( stamina ),
	SETTER( viewangles ),
	SETTER( god ),
	SETTER( notarget ),
	SETTER( damage_dealt_multiplier ),
	SETTER( damage_received_multiplier ),
	SETTER( speed_multiplier ),
	SETTER( ignore_self_damage ),
	{ nullptr, nullptr },
};

}  // namespace Lua

namespace Shared {
namespace Lua {
LUACORETYPEDEFINE( ::Lua::Client )

template <>
void ExtraInit<::Lua::Client>( lua_State* /*L*/, int /*metatable_index*/ )
{}
}  // namespace Lua
}  // namespace Shared
