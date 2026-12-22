# Build the co-op overlay: every mission's event bundle with the co-op Lua runtime appended to its
# mission script (research\28_HOST_DRIVEN_SESSION.md).
#
#   python coop_patch.py [--out <overlay root>] [m010 m020 ...]
#
# The runtime makes the HOST's mission script the only one that decides anything:
#   * host: every engine-dispatched handler (a function of this script whose name appears as a
#     string literal in it: the names handed to RegistHandle through ON_*/SetTimerWithHandler/...)
#     is reported to the port before it runs ("\1Cev" through print), with its arguments;
#   * join: the engine's own calls of those handlers do nothing; a 0.1 s timer polls the port for the
#     host's handler calls and replays them, in order, with the join's own eventOperation.
#   * solo (no co-op link): print("\1Crole") returns nothing and the runtime does not install.
# Nested calls (a handler calling another handler directly) pass through unchanged on both sides.
# Every AC the sortie builds runs a copy of the script of its own. The first one (player 1's build) hears
# everything, as in the original game (the port gives its event manager back what the second build took,
# coop_build.cpp), and is the only one that acts once both bodies stand; it watches both players.
import argparse
import functools
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bnd3tool as T  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DISC = os.path.join(ROOT, r"disc\PS3_GAME\USRDIR\bind\world")
OUT = os.path.join(ROOT, r"payload\overlay_coop")
KILL_TIMER = 492  # test aid only (AC4_COOP_TEST_AUTOKILL)
POLL_TIMER = 491  # no mission uses it (ids in use: 1..500 sparse; 491..495 are free in every script)
SECOND_TIMER = 493  # what waits for the second player's body, and the host's garbage collection
# Written to <overlay>\coop_overlay.txt. The port refuses an overlay with another number (kOverlayVersion
# in ac4-port\src\runtime\game\coop_session.h): raise both when the runtime below and the port change
# together.
OVERLAY_VERSION = 2

RUNTIME = r'''

-- ===== AC4 CO-OP RUNTIME (tools/coop_patch.py; research/28) =====
if __COOP_RT == nil then
	__COOP_RT = {}
	local R = __COOP_RT
	R.role = print( "\1Crole" )
	R.depth = 0
	R.orig = {}
	R.eo = nil
	R.skipped = 0
	local function ser( v )
		local t = type( v )
		if t == "number" then return "n" .. tostring( v )
		elseif t == "string" then return "s" .. v
		elseif t == "boolean" then if v then return "b1" else return "b0" end
		elseif t == "nil" then return "z"
		end
		return "u"
	end
	local function des( s )
		local c = string.sub( s, 1, 1 )
		local r = string.sub( s, 2 )
		if c == "n" then return tonumber( r )
		elseif c == "s" then return r
		elseif c == "b" then return r == "1"
		elseif c == "z" then return nil
		end
		return R.eo
	end
	-- Queries (Get*/Is*/Difficulty* functions, eventOperation:Get*/Is* methods, math.random) made while
	-- a handler runs: the host records their results with the event; the join's replay of the event
	-- gets the same results in the same order, so both scripts take the same branches whatever the
	-- local engine state (s28g: OnAllDestroyed read a different "KamikazeDeads" on each side).
	R.qorig = {}
	function R.isquery( k )
		return type( k ) == "string" and ( string.find( k, "^Get" ) or string.find( k, "^Is" ) or string.find( k, "^Difficulty" ) or string.find( k, "^Random" ) ) ~= nil
	end
	function R.qwrap( f, name )
		return function( ... )
			-- outside handlers, or inside another query (a Get* helper calling a Get* method): untouched
			if R.depth == 0 or R.inq then return f( unpack( arg ) ) end
			if R.rq ~= nil then
				R.rqi = R.rqi + 1
				local v = R.rq[ R.rqi ]
				if v ~= nil and v ~= "u" then return des( v ) end
			end
			R.inq = true
			local ok, r = pcall( f, unpack( arg ) )
			-- Co-op host: average GetApRateOfAC(PLAYER) across P1 (1000) & P2 (1001) per ACFA's rule,
			-- and take min distance for GetDistEntityPair(PLAYER, other) so either player triggers it.
			if ok and R.role == "host" and type( r ) == "number" then
				local p1 = ENTITY_ID__PLAYER or 1000
				if name == "GetApRateOfAC" and arg[ 2 ] == p1 then
					local ok2, r2 = pcall( f, arg[ 1 ], 1001 )
					if ok2 and type( r2 ) == "number" and r2 >= 0 and r2 <= 1.01 then
						r = ( r + r2 ) * 0.5
					end
				elseif name == "GetDistEntityPair" then
					-- a destroyed second player no longer counts as near anything
					local eo = arg[ 1 ]
					local okap, ap2 = pcall( function() return eo:GetApRateOfAC( 1001 ) end )
					if okap and type( ap2 ) == "number" and ap2 <= 0 then
						-- keep player 1's distance
					elseif arg[ 2 ] == p1 then
						local ok2, r2 = pcall( f, arg[ 1 ], 1001, arg[ 3 ] )
						if ok2 and type( r2 ) == "number" and r2 >= 0 and r2 < r then r = r2 end
					elseif arg[ 3 ] == p1 then
						local ok2, r2 = pcall( f, arg[ 1 ], arg[ 2 ], 1001 )
						if ok2 and type( r2 ) == "number" and r2 >= 0 and r2 < r then r = r2 end
					end
				end
			end
			R.inq = false
			if not ok then error( r, 0 ) end
			if R.q ~= nil then table.insert( R.q, ser( r ) ) end
			return r
		end
	end
	function R.wrapq_globals()
		local names = {}
		for k, v in pairs( _G ) do
			if type( v ) == "function" and R.isquery( k ) and R.qorig[ k ] == nil and R.orig[ k ] == nil then table.insert( names, k ) end
		end
		for _, k in ipairs( names ) do
			R.qorig[ k ] = _G[ k ]
			_G[ k ] = R.qwrap( _G[ k ], k )
		end
		if type( math ) == "table" and type( math.random ) == "function" and R.qorig[ "math.random" ] == nil then
			R.qorig[ "math.random" ] = math.random
			math.random = R.qwrap( math.random, "math.random" )
		end
		return table.getn( names )
	end
	-- What concerns the second player waits until that body stands: Initial and OnMissionStart run
	-- while the first player is being built (m200 switches the player's PA off there). "group" is the
	-- event-handle group a watch belongs to: scripts delete watches by group (m000, m350).
	R.pending = {}
	R.group = 0
	-- The runtime's own timers stay out of the script's handle groups: they would go with the group (m380
	-- leaves its group 2 selected, and deletes it later).
	function R.timer( eo, id, seconds, name )
		local group = R.group
		if group ~= 0 then eo:SetEventHandleGroup( 0 ) end
		SetTimerWithHandler( eo, id, seconds, name )
		if group ~= 0 then eo:SetEventHandleGroup( group ) end
	end
	function R.second( eo, f, watch )
		if table.getn( R.pending ) == 0 and ( R.p2_ready or print( "\1Cp2" ) ~= nil ) then
			R.p2_ready = true
			f( eo )
		else
			table.insert( R.pending, { f = f, watch = watch, group = R.group } )
		end
	end
	function R.drop_pending( which )
		local kept = {}
		for _, p in ipairs( R.pending ) do
			if not p.watch or not which( p.group ) then table.insert( kept, p ) end
		end
		R.pending = kept
	end
	function __CoopSecondPlayer( eventOperation )
		if R.p2_ready or print( "\1Cp2" ) ~= nil then
			R.p2_ready = true
			local pending, group = R.pending, R.group
			R.pending = {}
			for _, p in ipairs( pending ) do
				if p.watch then eventOperation:SetEventHandleGroup( p.group ) end
				local ok, err = pcall( p.f, eventOperation )
				if p.watch then eventOperation:SetEventHandleGroup( group ) end
				if not ok then print( "\1Clog\2second player: " .. tostring( err ) ) end
			end
		end
		-- the host goes on once a second for the garbage; the join's poll timer does that there
		if R.role == "host" or not R.p2_ready then
			if collectgarbage ~= nil then collectgarbage() end
			R.timer( eventOperation, %(secondtimer)d, 1, "__CoopSecondPlayer" )
		end
	end
	-- eventOperation methods: through the userdata's metatable (__index table or function).
	-- In addition to recording query results, repeat the script's effects on ENTITY_ID__PLAYER (1000)
	-- for entity 1001, so that the second player obeys the same mission hazards as the first: PA off, PA
	-- effects, altitude damage, PA energy supply (m040, m130, m160, m200, m360), and cannot die any more
	-- once the mission is decided (every MissionSuccess* / MissionFailure).
	local P2_MIRROR = {
		SetEnablePA = true,
		SetEnableSfxPAState = true,
		SetDamageAltitude = true,
		EnablePAEnergySupply = true,
		SetEnableImmortal = true,
	}
	function R.p2mwrap( f, name )
		return function( ... )
			local r = f( unpack( arg ) )
			if arg[ 2 ] == ( ENTITY_ID__PLAYER or 1000 ) and R.who ~= "2" then
				local a = arg
				R.second( a[ 1 ], function( eo )
					a[ 1 ] = eo
					a[ 2 ] = 1001
					f( unpack( a ) )
					print( "\1Clog\2second player too: " .. name )
				end )
			end
			return r
		end
	end
	-- the event-handle groups: which one is being filled, and which are deleted
	local GROUPS = {
		SetEventHandleGroup = function( g ) R.group = g end,
		DeleteHandlGroup = function( g ) R.drop_pending( function( p ) return p == g end ) end,
		DeleteAllHandleWhichIs = function( g ) R.drop_pending( function( p ) return p == g end ) end,
		DeleteAllHandleExceptFor = function( g ) R.drop_pending( function( p ) return p ~= g end ) end,
		DeleteAllHandle = function() R.drop_pending( function() return true end ) end,
	}
	function R.gwrap( f, name )
		return function( ... )
			-- Deleting every handle reaches those of the mission's object scripts too. On the join that
			-- would stop their polling (m350: the boss never blew up there) or, called by one of them,
			-- this script's; the watches themselves do nothing there, so they can stay.
			if R.role == "join" and ( name == "DeleteAllHandle" or name == "DeleteAllHandleExceptFor" ) then return end
			local r = f( unpack( arg ) )
			GROUPS[ name ]( arg[ 2 ] )
			-- these two take the runtime's own timer with them
			if ( name == "DeleteAllHandle" or name == "DeleteAllHandleExceptFor" ) and R.who ~= "2" then
				R.timer( arg[ 1 ], %(secondtimer)d, 1, "__CoopSecondPlayer" )
			end
			return r
		end
	end
	function R.mwrap( f, name )
		if R.isquery( name ) then return R.qwrap( f, name ) end
		if P2_MIRROR[ name ] then return R.p2mwrap( f, name ) end
		if GROUPS[ name ] then return R.gwrap( f, name ) end
		return nil
	end
	function R.wrapq_methods( eo )
		if R.methods_done or type( eo ) ~= "userdata" then return end
		R.methods_done = true
		local ok, mt = pcall( getmetatable, eo )
		if not ok or type( mt ) ~= "table" then return end
		local idx = mt.__index
		if type( idx ) == "table" then
			local n = 0
			for k, v in pairs( idx ) do
				if type( v ) == "function" then
					local w = R.mwrap( v, k )
					if w ~= nil then idx[ k ] = w; n = n + 1 end
				end
			end
			print( "\1Clog\2" .. n .. " eventOperation method(s) wrapped (table)" )
		elseif type( idx ) == "function" then
			local cache = {}
			mt.__index = function( t, k )
				local v = idx( t, k )
				if type( v ) == "function" then
					if cache[ k ] == nil then cache[ k ] = R.mwrap( v, k ) or v end
					return cache[ k ]
				end
				return v
			end
			print( "\1Clog\2eventOperation methods wrapped through __index function" )
		end
	end
	local function split( s, sep )
		local out = {}
		if s == nil or s == "" then return out end
		local i = 1
		while true do
			local j = string.find( s, sep, i, 1 )
			if j == nil then table.insert( out, string.sub( s, i ) ); break end
			table.insert( out, string.sub( s, i, j - 1 ) )
			i = j + 1
		end
		return out
	end
	-- host: "the player is far from X" (WatchEntityDistFarInfinity) holds only while both players are.
	-- The matching "near" is watched for either one: without this the two handlers alternated every
	-- frame while only the second player was near (m000's convoy flag, m350's boss speed).
	R.far = {}
	function R.p2_near( far )
		local near = false
		pcall( function()
			local ap = R.eo:GetApRateOfAC( 1001 )
			local dist = R.eo:GetDistEntityPair( 1001, far.other )
			near = type( ap ) == "number" and ap > 0 and type( dist ) == "number" and dist >= 0 and dist < far.dist
		end )
		return near
	end
	function R.wrap( name )
		local f = _G[ name ]
		if type( f ) ~= "function" or R.orig[ name ] ~= nil then return end
		R.orig[ name ] = f
		_G[ name ] = function( ... )
			if R.depth > 0 then
				return f( unpack( arg ) )
			end
			if type( arg[ 1 ] ) == "userdata" then R.eo = arg[ 1 ]; R.wrapq_methods( arg[ 1 ] ) end
			-- host: the second copy runs what belongs to its build (Initial, OnMissionStart: the last word on
			-- the state of the mission must be OnMissionStart's, not its Initial's) and nothing after it. The
			-- region watches it registered there would otherwise do everything twice.
			if R.role == "host" and R.who == "2" and not R.in_initial then
				if R.silent == nil and print( "\1Cp2build" ) == nil then R.silent = {} end
				if R.silent ~= nil then
					if R.silent[ name ] == nil then print( "\1Clog\2second copy: " .. name .. " left to the first" ) end
					R.silent[ name ] = true
					return
				end
			end
			if R.far[ name ] ~= nil and R.p2_near( R.far[ name ] ) then return end
			if R.role == "join" then
				R.skipped = R.skipped + 1
				if R.skipped <= 200 then print( "\1Clog\2join: local " .. name .. " left to the host" ) end
				return
			end
			local s = name
			for i = 1, arg.n do s = s .. "\2" .. ser( arg[ i ] ) end
			R.depth = 1
			R.q = {}
			print( "\1Chbeg" )
			local r = { pcall( f, unpack( arg ) ) }
			print( "\1Chend" )
			R.depth = 0
			-- published after the run: the query results it saw go with it ("\3" then "\2"-separated).
			-- The second argument says which player's copy ran it: the port drops the other copy's
			-- publication of the same call, so the join runs it once. "level": an endless watch calls
			-- this every frame while it holds; the port publishes it now and then.
			local level = nil
			if R.level[ name ] then level = "level" end
			print( "\1Cev\2" .. s .. "\3" .. table.concat( R.q, "\2" ), R.who, level )
			R.q = nil
			if not r[ 1 ] then error( r[ 2 ], 0 ) end
			table.remove( r, 1 )
			return unpack( r )
		end
	end
	-- join: the polling makes garbage all mission long, and the game's Lua states share one small
	-- heap that ran out before Lua's own threshold started a collection (frozen game, m040 after
	-- ~35 s). Collect about once a second.
	function R.gc()
		R.polls = ( R.polls or 0 ) + 1
		if math.mod( R.polls, 10 ) == 0 and collectgarbage ~= nil then
			collectgarbage()
		end
	end
	function __CoopPoll( eventOperation )
		R.eo = eventOperation
		R.wrapq_methods( eventOperation )
		for k = 1, 64 do
			local s = print( "\1Cpoll" )
			if s == nil then break end
			-- Native C++ player-object event originated by an unpatched chara script on host.
			if string.sub( s, 1, 3 ) == "\1N\2" then
				print( "\1Cexec\2" .. s )
			else
				local cut = string.find( s, "\3", 1, 1 )
				local head, tail = s, ""
				if cut ~= nil then head = string.sub( s, 1, cut - 1 ); tail = string.sub( s, cut + 1 ) end
				local fields = split( head, "\2" )
				local name = fields[ 1 ]
				local f = R.orig[ name ]
				if f == nil then f = _G[ name ] end
				if type( f ) == "function" then
					local a = { n = table.getn( fields ) - 1 }
					for m = 2, table.getn( fields ) do a[ m - 1 ] = des( fields[ m ] ) end
					R.rq = split( tail, "\2" )
					R.rqi = 0
					R.depth = 1
					print( "\1Chbeg" )
					local ok, err = pcall( f, unpack( a ) )
					print( "\1Chend" )
					R.depth = 0
					if R.rqi ~= table.getn( R.rq ) then
						print( "\1Clog\2replay " .. tostring( name ) .. ": " .. R.rqi .. " query(ies) here, " .. table.getn( R.rq ) .. " on the host" )
					end
					R.rq = nil
					if not ok then print( "\1Clog\2replay " .. tostring( name ) .. " failed: " .. tostring( err ) ) end
				else
					print( "\1Clog\2replay: no handler " .. tostring( name ) )
				end
			end
		end
		R.gc()
		R.timer( eventOperation, %(timer)d, 0.1, "__CoopPoll" )
	end
	-- host, first copy: what the script watches player 1 (ENTITY_ID__PLAYER, 1000) for, it watches the
	-- second player (entity 1001: the port renumbers that body, research/28 s28y) for too: death, leaving
	-- the mission area, reaching a place.
	--   * A one-time watch counts for both players: whoever comes first sets it off, the other one's is
	--     then used up. Every such watch has a function of its own, "__CoopW<n>", so that two watches
	--     with the same handler are told apart.
	--   * Endless watches call their handler every frame while they hold ("level" in the event).
	--   * Once the mission has its result, the second player's watches are over: player 1 cannot die or
	--     fail it any more either.
	-- (A function per name: Lua 5.0 closures made in a for loop do not keep the loop variable, s28z4; and
	-- no "..." in expressions, 5.0 has only arg.)
	R.level = {}
	R.proxies = 0
	R.handler_of = {}
	function R.proxy( watch, second )
		R.proxies = R.proxies + 1
		local p = "__CoopW" .. R.proxies
		R.handler_of[ p ] = watch.name
		_G[ p ] = function( ... )
			if watch.done then return end
			if second then
				if print( "\1Cflag\2has_result" ) ~= nil then return end
				print( "\1Clog\2set off by the second player: " .. watch.name )
			end
			watch.done = true
			return _G[ watch.name ]( unpack( arg ) )
		end
		return p
	end
	-- register( eo, player, handler ) makes one watch of the script
	function R.watch_both( eo, name, endless, register )
		local P1, P2 = ENTITY_ID__PLAYER or 1000, 1001
		if endless then
			R.level[ name ] = true
			register( eo, P1, name )
			R.second( eo, function( e ) register( e, P2, name ) end, true )
			return
		end
		local watch = { name = name }
		register( eo, P1, R.proxy( watch, false ) )
		R.second( eo, function( e )
			if not watch.done then register( e, P2, R.proxy( watch, true ) ) end
		end, true )
	end
	function R.watch_players()
		local P1 = ENTITY_ID__PLAYER or 1000
		-- f( eo, player, handler )
		local function watch_player( fname, endless )
			local f = _G[ fname ]
			if type( f ) ~= "function" then return end
			_G[ fname ] = function( eo, id, name )
				if id ~= P1 or type( name ) ~= "string" then return f( eo, id, name ) end
				if fname == "ON_DEAD_ENTITY" then R.p1_dead_watched = true end
				R.watch_both( eo, name, endless, f )
			end
		end
		-- f( eo, region, player, handler )
		local function watch_region( fname )
			local f = _G[ fname ]
			if type( f ) ~= "function" then return end
			_G[ fname ] = function( eo, region, id, name )
				if id ~= P1 or type( name ) ~= "string" then return f( eo, region, id, name ) end
				R.watch_both( eo, name, false, function( e, player, h ) f( e, region, player, h ) end )
			end
		end
		-- f( eo, player, other entity, distance, handler )
		local function watch_distance( fname, endless )
			local f = _G[ fname ]
			if type( f ) ~= "function" then return end
			_G[ fname ] = function( eo, id, other, dist, name )
				if id ~= P1 or type( name ) ~= "string" then return f( eo, id, other, dist, name ) end
				R.watch_both( eo, name, endless, function( e, player, h ) f( e, player, other, dist, h ) end )
			end
		end
		watch_player( "ON_DEAD_ENTITY" )
		watch_player( "ObserveMissionRegionOut" )
		watch_player( "ObserveMissionRegionTimeout" )
		watch_player( "ObserveNoticeRegionLostInfinity", true )
		watch_region( "ObserveRegionExist" )
		watch_region( "ObserveRegionIn" )
		watch_region( "ObserveRegionOut" )
		watch_distance( "WatchEntityDistNear" )
		watch_distance( "WatchEntityDistNearInfinity", true )
		if type( WatchEntityDistFarInfinity ) == "function" then
			local f = WatchEntityDistFarInfinity
			WatchEntityDistFarInfinity = function( eo, a, b, dist, name )
				if a == P1 and type( name ) == "string" then
					R.far[ name ] = { other = b, dist = dist }
					R.level[ name ] = true
				end
				return f( eo, a, b, dist, name )
			end
		end
		if type( SendUserMessageToEntity ) == "function" then
			local f = SendUserMessageToEntity
			SendUserMessageToEntity = function( eo, id, a3, a4, a5 )
				f( eo, id, a3, a4, a5 )
				if id == P1 then R.second( eo, function( e ) f( e, 1001, a3, a4, a5 ) end ) end
			end
		end
	end
	function R.install_initial()
		local init = _G[ "Initial" ]
		if type( init ) ~= "function" or R.init_done then return end
		R.init_done = true
		_G[ "Initial" ] = function( eventOperation )
			-- One copy of this script runs per player body, each with its own event manager and
			-- eventOperation. The port records which per-player object each copy drives and sends the player
			-- actions aimed at the second one (ending flow, mission CAP, mission mode, immortal) to the
			-- first, the local player, too (research/28, runs s28h-s28s).
			local who = print( "\1Cwho", eventOperation )
			R.who = who
			if R.role == "host" and who ~= "2" and not R.watching then
				R.watching = true
				R.watch_players()
			end
			R.wrapq_methods( eventOperation )
			R.in_initial = true
			init( eventOperation )
			R.in_initial = false
			R.eo = eventOperation
			-- For missions whose mXXX.lua left ON_DEAD_ENTITY(PLAYER) commented out (m080/m090/m200/
			-- m210/m220/m280/m380, delegating death to mXXX_player.lua): watch both players as a safety
			-- net on the host. Because mXXX_player.lua fires synchronously before ON_DEAD_ENTITY
			-- dispatches, has_result is already set if the chara script handled it; otherwise fire
			-- MissionFailure_PlayerIsDead immediately.
			if R.role == "host" and who ~= "2" and not R.p1_dead_watched and type( ON_DEAD_ENTITY ) == "function" then
				print( "\1Clog\2fallback death watch installed for P1/P2 (mXXX.lua has no ON_DEAD_ENTITY)" )
				ON_DEAD_ENTITY( eventOperation, ENTITY_ID__PLAYER or 1000, "__CoopFallbackDead" )
			end
			if who ~= "2" then
				SetTimerWithHandler( eventOperation, %(secondtimer)d, 0.2, "__CoopSecondPlayer" )
			end
			print( "\1Clog\2runtime ready: role " .. tostring( R.role ) .. ", player copy " .. tostring( who ) )
			if R.role == "join" and who ~= "2" then
				SetTimerWithHandler( eventOperation, %(timer)d, 0.1, "__CoopPoll" )
			end
			-- test aid (host, AC4_COOP_TEST_AUTOKILL=<seconds>): every enemy group dies after the delay,
			-- so the end of a mission can be exercised without playing it
			local ak = tonumber( print( "\1Cflag\2autokill" ) or "" )
			if R.role == "host" and ak ~= nil and who ~= "2" then
				SetTimerWithHandler( eventOperation, %(killtimer)d, ak, "__CoopAutoKill" )
			end
			-- test aid (host, AC4_COOP_TEST_KILLP2=<seconds>, not with autokill: same timer id): the
			-- second player's body is killed once, to exercise that player's death path
			local kp = tonumber( print( "\1Cflag\2killp2" ) or "" )
			if R.role == "host" and kp ~= nil and ak == nil and who ~= "2" then
				SetTimerWithHandler( eventOperation, %(killtimer)d, kp, "__CoopKillP2" )
			end
			-- test aid (host, AC4_COOP_TEST_KILLP1=<seconds>): kills P1 (host) once to test host-death sync
			local kp1 = tonumber( print( "\1Cflag\2killp1" ) or "" )
			if R.role == "host" and kp1 ~= nil and ak == nil and kp == nil and who ~= "2" then
				SetTimerWithHandler( eventOperation, %(killtimer)d, kp1, "__CoopKillP1" )
			end
			-- test aid (host, autotest smoke): completes mission cleanly after delay to verify full loop
			local ats = tonumber( print( "\1Cflag\2autotest_succeed" ) or "" )
			if R.role == "host" and ats ~= nil and ak == nil and kp == nil and kp1 == nil and who ~= "2" then
				SetTimerWithHandler( eventOperation, %(killtimer)d, ats, "__CoopTestSucceed" )
			end
		end
	end
	function __CoopTestSucceed( eventOperation )
		print( "\1Clog\2autotest: firing mission success" )
		if type( SetMissionResult_Success ) == "function" then
			SetMissionResult_Success( eventOperation, 0 )
		else
			eventOperation:SetMissionResult( 3 )
		end
		if type( OnMissionSuccess ) == "function" then
			OnMissionSuccess( eventOperation )
		elseif type( MissionSuccess ) == "function" then
			MissionSuccess( eventOperation, 0 )
		else
			eventOperation:SetMissionEndingFlowCAPEvent( 1 )
		end
	end
	function __CoopFallbackDead( eventOperation )
		if R.fallback_fired then return end
		if print( "\1Cflag\2has_result" ) ~= nil then
			print( "\1Clog\2fallback death: mission result already set by chara script" )
			return
		end
		R.fallback_fired = true
		__CoopFallbackFail( eventOperation )
	end
	function __CoopFallbackFail( eventOperation )
		print( "\1Clog\2fallback death: firing MissionFailure_PlayerIsDead" )
		if type( MissionFailure_PlayerIsDead ) == "function" then
			MissionFailure_PlayerIsDead( eventOperation, 0 )
		end
	end
	function __CoopKillP1( eventOperation )
		print( "\1Clog\2killp1: KillEntity 1000" )
		eventOperation:KillEntity( ENTITY_ID__PLAYER or 1000 )
	end
	function __CoopKillP2( eventOperation )
		print( "\1Clog\2killp2: KillEntity 1001" )
		eventOperation:KillEntity( 1001 )
	end
	function __CoopAutoKill( eventOperation )
		-- what to kill: the names the test suite found for this mission, or every "..._GP_ALLENEMY"
		local names = {}
		local given = print( "\1Cflag\2killnames" )
		if given ~= nil then names = split( given, "," )
		else
			for k, v in pairs( _G ) do
				if type( k ) == "string" and string.find( k, "_GP_ALLENEMY$" ) then table.insert( names, "g:" .. k ) end
			end
		end
		for _, k in ipairs( names ) do
			local group = string.sub( k, 1, 2 ) == "g:"  -- "g:<name>" an event group, "e:<name>" one entity
			local v = _G[ string.sub( k, 3 ) ]
			if type( v ) ~= "number" then v = nil
			elseif group then eventOperation:KillEventGroup( v )
			else eventOperation:KillEntity( v ) end
			print( "\1Clog\2autokill: " .. k .. " " .. tostring( v ) )
		end
		-- later waves of the same groups appear after the first kill (s28r): keep killing every 5 s,
		-- until a success handler has run (killing on through the ending held it on black, s28t/s28u)
		-- (the port stops answering "autokill" once a success handler ran, in either copy of the script)
		if print( "\1Cflag\2autokill" ) ~= nil then
			__COOP_RT.timer( eventOperation, %(killtimer)d, 5, "__CoopAutoKill" )
		end
	end
end
if __COOP_RT.role == "host" or __COOP_RT.role == "join" then
	for _, n in ipairs( { %(names)s } ) do __COOP_RT.wrap( n ) end
	__COOP_RT.wrap( "__CoopFallbackFail" )
	__COOP_RT.wrap( "__CoopTestSucceed" )
	__COOP_RT.install_initial()
	print( "\1Clog\2queries: " .. __COOP_RT.wrapq_globals() .. " global function(s)" )
end
-- ===== end of the co-op runtime =====
'''

SUB_RUNTIME = r'''

-- ===== AC4 CO-OP SUB-SCRIPT RUNTIME (tools/coop_patch.py) =====
if __COOP_SRT == nil then
	__COOP_SRT = {}
	local R = __COOP_SRT
	R.role = print( "\1Crole" )
	R.depth = 0
	R.orig = {}
	R.qorig = {}
	R.eo = nil
	R.mts = {}
	local function ser( v )
		local t = type( v )
		if t == "number" then return "n" .. tostring( v )
		elseif t == "string" then return "s" .. v
		elseif t == "boolean" then if v then return "b1" else return "b0" end
		elseif t == "nil" then return "z"
		end
		return "u"
	end
	local function des( s )
		local c = string.sub( s, 1, 1 )
		local r = string.sub( s, 2 )
		if c == "n" then return tonumber( r )
		elseif c == "s" then return r
		elseif c == "b" then return r == "1"
		elseif c == "z" then return nil
		end
		return R.eo
	end
	local function split( s, sep )
		local out = {}
		if s == nil or s == "" then return out end
		local i = 1
		while true do
			local j = string.find( s, sep, i, 1 )
			if j == nil then table.insert( out, string.sub( s, i ) ); break end
			table.insert( out, string.sub( s, i, j - 1 ) )
			i = j + 1
		end
		return out
	end
	-- host: what the handler read (game state, random numbers, difficulty); join: the replayed handler
	-- gets the same results in the same order, as in the main mission script
	function R.isquery( k )
		return type( k ) == "string" and ( string.find( k, "^Get" ) or string.find( k, "^Is" ) or string.find( k, "^Difficulty" ) or string.find( k, "^Random" ) ) ~= nil
	end
	function R.qwrap( f )
		return function( ... )
			if R.depth == 0 or R.inq then return f( unpack( arg ) ) end
			if R.rq ~= nil then
				R.rqi = R.rqi + 1
				local v = R.rq[ R.rqi ]
				-- "u": an object (an event interface, the value manager): this machine's own one
				if v ~= nil and v ~= "u" then return des( v ) end
			end
			R.inq = true
			local ok, r = pcall( f, unpack( arg ) )
			R.inq = false
			if not ok then error( r, 0 ) end
			if R.q ~= nil then table.insert( R.q, ser( r ) ) end
			if type( r ) == "userdata" then R.wrapq_methods( r ) end
			return r
		end
	end
	-- join, as in the main mission script: deleting every handle would stop the polling of all the
	-- mission's scripts, and the polling timer stays out of the script's handle groups
	function R.mwrap( f, name )
		if R.isquery( name ) then return R.qwrap( f ) end
		if R.role ~= "join" then return nil end
		if name == "DeleteAllHandle" or name == "DeleteAllHandleExceptFor" then return function() end end
		if name == "SetEventHandleGroup" then
			return function( eo, g )
				R.group = g
				return f( eo, g )
			end
		end
		return nil
	end
	-- the methods of eventOperation and of the objects it hands out, through each one's metatable
	function R.wrapq_methods( u )
		if type( u ) ~= "userdata" then return end
		local ok, mt = pcall( getmetatable, u )
		if not ok or type( mt ) ~= "table" or R.mts[ mt ] then return end
		R.mts[ mt ] = true
		local idx = mt.__index
		if type( idx ) == "table" then
			for k, v in pairs( idx ) do
				if type( v ) == "function" then
					local w = R.mwrap( v, k )
					if w ~= nil then idx[ k ] = w end
				end
			end
		elseif type( idx ) == "function" then
			local cache = {}
			mt.__index = function( t, k )
				local v = idx( t, k )
				if type( v ) == "function" then
					if cache[ k ] == nil then cache[ k ] = R.mwrap( v, k ) or v end
					return cache[ k ]
				end
				return v
			end
		end
	end
	function R.wrapq_globals()
		local names = {}
		for k, v in pairs( _G ) do
			-- not the handlers (some are named Get...): those must run on replay, not return a value
			if type( v ) == "function" and R.isquery( k ) and R.qorig[ k ] == nil and R.orig[ k ] == nil then table.insert( names, k ) end
		end
		for _, k in ipairs( names ) do
			R.qorig[ k ] = _G[ k ]
			_G[ k ] = R.qwrap( _G[ k ] )
		end
		if type( math ) == "table" and type( math.random ) == "function" and R.qorig[ "math.random" ] == nil then
			R.qorig[ "math.random" ] = math.random
			math.random = R.qwrap( math.random )
		end
	end
	function R.wrap( name )
		local f = _G[ name ]
		if type( f ) ~= "function" or R.orig[ name ] ~= nil then return end
		R.orig[ name ] = f
		_G[ name ] = function( ... )
			if R.depth > 0 then return f( unpack( arg ) ) end
			if type( arg[ 1 ] ) == "userdata" then R.eo = arg[ 1 ]; R.wrapq_methods( arg[ 1 ] ) end
			if R.role == "join" then return end
			-- which object this call is for, asked before the handler can destroy it
			local sid = print( "\1Csid\2%(script)s", arg[ 1 ] )
			local s = name
			for i = 1, arg.n do s = s .. "\2" .. ser( arg[ i ] ) end
			R.depth = 1
			R.q = {}
			print( "\1Chbeg" )
			local r = { pcall( f, unpack( arg ) ) }
			print( "\1Chend" )
			R.depth = 0
			if sid ~= nil then
				print( "\1Csev\2" .. sid .. "\2" .. s .. "\3" .. table.concat( R.q, "\2" ) )
			end
			R.q = nil
			if not r[ 1 ] then error( r[ 2 ], 0 ) end
			table.remove( r, 1 )
			return unpack( r )
		end
	end
	-- join: the polling makes garbage all mission long, and the game's Lua states share one small
	-- heap that ran out before Lua's own threshold started a collection (frozen game, m040 after
	-- ~35 s). Collect about once a second.
	function R.gc()
		R.polls = ( R.polls or 0 ) + 1
		if math.mod( R.polls, 40 ) == 0 and collectgarbage ~= nil then
			collectgarbage()
		end
	end
	function __CoopSubPoll( eventOperation )
		R.eo = eventOperation
		R.wrapq_methods( eventOperation )
		-- every instance has its own timer; each takes only the events of its own object
		local sid = print( "\1Csid\2%(script)s", eventOperation )
		if sid ~= nil then
			local cmd = "\1Cspoll\2" .. sid
			for k = 1, 64 do
				local s = print( cmd )
				if s == nil then break end
				local cut = string.find( s, "\3", 1, 1 )
				local head, tail = s, ""
				if cut ~= nil then head = string.sub( s, 1, cut - 1 ); tail = string.sub( s, cut + 1 ) end
				local fields = split( head, "\2" )
				local name = fields[ 1 ]
				local f = R.orig[ name ]
				if f == nil then f = _G[ name ] end
				if type( f ) == "function" then
					local a = { n = table.getn( fields ) - 1 }
					for m = 2, table.getn( fields ) do a[ m - 1 ] = des( fields[ m ] ) end
					R.rq = split( tail, "\2" )
					R.rqi = 0
					R.depth = 1
					print( "\1Chbeg" )
					local ok, err = pcall( f, unpack( a ) )
					print( "\1Chend" )
					R.depth = 0
					if R.rqi ~= table.getn( R.rq ) then
						print( "\1Clog\2sub replay " .. sid .. " " .. tostring( name ) .. ": " .. R.rqi .. " query(ies) here, " .. table.getn( R.rq ) .. " on the host" )
					end
					R.rq = nil
					if not ok then print( "\1Clog\2sub replay " .. sid .. ":" .. tostring( name ) .. " failed: " .. tostring( err ) ) end
				end
			end
		end
		R.gc()
		local group = R.group
		if group ~= nil and group ~= 0 then eventOperation:SetEventHandleGroup( 0 ) end
		SetTimerWithHandler( eventOperation, %(timer)d, 0.15, "__CoopSubPoll" )
		if group ~= nil and group ~= 0 then eventOperation:SetEventHandleGroup( group ) end
	end
	function R.install_initial()
		local init = _G[ "Initial" ]
		if type( init ) ~= "function" or R.init_done then return end
		R.init_done = true
		_G[ "Initial" ] = function( eventOperation )
			R.eo = eventOperation
			print( "\1Csinit\2%(script)s", eventOperation )
			init( eventOperation )
			if R.role == "join" then
				SetTimerWithHandler( eventOperation, %(timer)d, 0.15, "__CoopSubPoll" )
			end
		end
	end
end
if __COOP_SRT.role == "host" or __COOP_SRT.role == "join" then
	for _, n in ipairs( { %(names)s } ) do __COOP_SRT.wrap( n ) end
	__COOP_SRT.install_initial()
	__COOP_SRT.wrapq_globals()
end
-- ===== end of the co-op sub-script runtime =====
'''


# (once per script: no script watches for the player's hits with more than one handler)
HIT_RUNTIME = r'''

-- ===== AC4 CO-OP: hits by either player (tools/coop_patch.py) =====
function __CoopHitBy( eventOperation, name )
	if print( "\1Crole" ) == nil then
		OBSERVE_DAMAGE_OWNER__MYSELF( eventOperation, ENTITY_ID__PLAYER, name )
	else
		__CoopHitDone = false
		OBSERVE_DAMAGE_OWNER__MYSELF( eventOperation, ENTITY_ID__PLAYER, "__CoopHit" )
		OBSERVE_DAMAGE_OWNER__MYSELF( eventOperation, 1001, "__CoopHit" )
	end
end
function __CoopHit( eventOperation )
	if __CoopHitDone then return end
	__CoopHitDone = true
	%(handler)s( eventOperation )
end
'''


# (AI scripts; the engine answers for a player who is not there with the default, 99999999)
DIST_RUNTIME = r'''

-- ===== AC4 CO-OP: distance to the nearer player (tools/coop_patch.py) =====
function __CoopPlayerDist( context, id )
	local d = GetDistanceEntityToEntity( context, ENTITY_ID__PLAYER, id )
	if print( "\1Crole" ) ~= nil then
		local d2 = GetDistanceEntityToEntity( context, 1001, id )
		if d2 < d then d = d2 end
	end
	return d
end
'''


# AI scripts that ask whether the player is in some area. What that means with two players:
#   any     it wakes the enemy or lets it open fire: either player counts
#   target  the enemy holds its fire or moves otherwise because of where the player it deals with is (in the
#           tower, under the gun): the player it is targeting counts, else player 1. With "any", one player in
#           the tower would keep the enemies from fighting the other one outside.
# Some zones are not defined where the script runs (m250_ and m260_PT_INNTER_TOWER, m380_MISSILE_SHOOT2 and 3
# are spelled wrong; 150_laser_cannon.lua does not load its mission's zones at all): never entered in the
# original either, and they stay so. An empty zone is every other one of the script.
REGION_CHECKS = {
    "020_laser_cannon.lua": {"": "any"},
    "020_missiler.lua": {"": "any"},
    "020_takyaku_sniper.lua": {"": "any"},
    "100_battery.lua": {"": "target"},
    "110_ac_r.lua": {"": "any"},
    "120_bs_cannon.lua": {"": "any"},
    "120_bs_torpede.lua": {"": "any"},
    "120_heli.lua": {"": "any"},
    "120_l_heli.lua": {"": "any"},
    "120_missile_ship.lua": {"": "ship"},
    "150_ac_hasen11.lua": {"": "any", "m150_CENTRAL_TOWER": "target"},
    "150_ac_rheinmetall20.lua": {"": "any"},
    "150_laser_cannon.lua": {"": "target"},
    "190_m_missile.lua": {"": "any"},
    "210_ac_a.lua": {"": "any"},
    "210_ac_r.lua": {"": "any"},
    "220_proto_next.lua": {"": "target", "m220_PT_ARENA": "any"},
    "250_laser_cannon.lua": {"": "target"},
    "260_aldra_ac.lua": {"": "target"},
    "260_bomber.lua": {"": "target"},
    "260_laser_cannon.lua": {"": "target"},
    "270_arisawa_ac.lua": {"": "any"},
    "330_rocket.lua": {"": "any"},
    "380_missile_vehicle.lua": {"": "any"},
}
REGION_NAMES = {"any": "__CoopAnyInRegion", "target": "__CoopTargetInRegion", "ship": "__CoopShipInRegion"}
REGION_RUNTIME = {
    "any": r'''

-- ===== AC4 CO-OP: either player in an area (tools/coop_patch.py) =====
function __CoopAnyInRegion( context, id )
	if PlayerIsInRegion( context, id ) then return true end
	return id ~= nil and EntityIsInRegion( context:GetAiContext(), 1001, id ) and print( "\1Cp2in\002@SCRIPT@ any" ) ~= nil
end
''',
    "target": r'''

-- ===== AC4 CO-OP: the targeted player in an area (tools/coop_patch.py) =====
function __CoopTargetInRegion( context, id )
	if id ~= nil and GetEntityIdOfTarget( context ) == 1001 and print( "\1Cp2in\002@SCRIPT@ target" ) ~= nil then
		return EntityIsInRegion( context:GetAiContext(), 1001, id )
	end
	return PlayerIsInRegion( context, id )
end
''',
    # m120: three missile ships, each with zones of its own, and the first ship whose zone the player is in
    # is the one that fires. With both players counted at once, one player's zone would silence the ship that
    # covers the other's. So a ship looks at player 1, or at player 2 if only that one is in its zones.
    "ship": r'''

-- ===== AC4 CO-OP: each missile ship looks at the player in its own zones (tools/coop_patch.py) =====
__CoopZones = { %s }
function __CoopShipInRegion( context, id )
	if __CoopWho == 1001 then return EntityIsInRegion( context:GetAiContext(), 1001, id ) end
	return PlayerIsInRegion( context, id )
end
function __CoopShipOf( context, who )
	for k, zones in ipairs( __CoopZones ) do
		for _, id in ipairs( zones ) do
			if EntityIsInRegion( context:GetAiContext(), who, id ) then return k end
		end
	end
end
__CoopMainAttack = MainAttack
function MainAttack( context )
	local me = GetCommonParam( context, 0 )
	__CoopWho = ENTITY_ID__PLAYER
	if __CoopShipOf( context, 1001 ) == me and __CoopShipOf( context, ENTITY_ID__PLAYER ) ~= me
	   and print( "\1Cp2in\002@SCRIPT@ ship" ) ~= nil then __CoopWho = 1001 end
	__CoopMainAttack( context )
end
''',
}


def region_checks(script, txt):
    """The script with its area checks for two players, and how many there were."""
    modes = REGION_CHECKS.get(script)
    if modes is None:
        return txt, 0
    used, count = [], 0

    def one(m):
        nonlocal count
        mode = modes.get(m[2], modes[""])
        if mode not in used:
            used.append(mode)
        count += 1
        return REGION_NAMES[mode] + m[1] + m[2]

    lines = []
    for line in txt.split("\n"):
        code, dash, comment = line.partition("--")
        lines.append(re.sub(r"PlayerIsInRegion(\s*\(\s*context\s*,\s*)(\w+)", one, code) + dash + comment)
    zones = {}
    for ship, zone in re.findall(r"(?<=[ \t])(?:m120_PT_VMIS_TRIGGER_)(\d)_(\d)", txt):
        zones.setdefault(ship, []).append("m120_PT_VMIS_TRIGGER_%s_%s" % (ship, zone))
    out = "\n".join(lines)
    for mode in used:
        code = REGION_RUNTIME[mode]
        if mode == "ship":
            code = code % ", ".join("{ %s }" % ", ".join(zones[k]) for k in sorted(zones))
        out += code.replace("@SCRIPT@", script).replace("\n", "\r\n")
    if not count:
        raise SystemExit("%s: no area check found (another version of the script?)" % script)
    return out, count


INCLUDES = os.path.join(ROOT, r"disc\PS3_GAME\USRDIR\common\event\include")


def defined_in(text):
    return set(re.findall(r"^\s*function\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(", text, flags=re.M))


@functools.lru_cache(maxsize=None)
def include_functions():
    """Functions of the shared includes (every mission script loads them)."""
    out = set()
    for name in ("msgmacro.lua", "misc.lua", "inlfunc.lua"):
        with open(os.path.join(INCLUDES, name), "rb") as f:
            out |= defined_in(f.read().decode("cp932", errors="replace"))
    return out


def handlers(src):
    """Functions named by a string literal of this script: its own, or one of the shared includes
    (m030 hands "MissionFailure_PlayerIsDead" itself to the end of its death message)."""
    text = src.decode("cp932", errors="replace")
    # strip comments so commented-out registrations do not count
    text = re.sub(r"--\[\[.*?\]\]", "", text, flags=re.S)
    text = re.sub(r"--[^\n]*", "", text)
    defined = defined_in(text) | include_functions()
    literal = set(re.findall(r'"([A-Za-z_][A-Za-z0-9_]*)"', text))
    return sorted((defined & literal) - {"Initial"})


def patch(mid, out_root):
    src = os.path.join(DISC, mid + "_event.000")
    orig, entries = T.parse(src)
    for e in entries:
        if re.search(r"event/mission/m\d{3}\.lua$", e["name"].replace("\\", "/")):  # m051 carries m050.lua
            d = bytes(e["data"])
            if b"AC4 CO-OP RUNTIME" in d:
                raise SystemExit("%s is already patched (the disc copy must be pristine)" % mid)
            names = handlers(d)
            code = RUNTIME % {"timer": POLL_TIMER, "killtimer": KILL_TIMER, "secondtimer": SECOND_TIMER,
                              "names": ", ".join('"%s"' % n for n in names)}
            e["data"] = bytearray(d + code.replace("\n", "\r\n").encode("ascii"))
            break
    else:
        print(mid, "mission script not found; skipped")
        return None
    dst_dir = os.path.join(out_root, r"PS3_GAME\USRDIR\bind\world")
    os.makedirs(dst_dir, exist_ok=True)
    dst = os.path.join(dst_dir, mid + "_event.000")
    with open(dst, "wb") as f:
        f.write(T.build(orig, entries))
    # verify: the rebuilt bundle parses and carries the runtime
    _, chk = T.parse(dst)
    ok = any(b"AC4 CO-OP RUNTIME" in bytes(c["data"]) for c in chk)
    print("%s: %d handler(s) %s -> %s" % (mid, len(names), "OK" if ok else "VERIFY FAILED", dst))
    return names


def patch_mission(mid, out_root):
    """Patch P1-hardcoded AI / boss hooks inside mXXX_mission.000 (solo-safe, gated on print('\\1Crole'))."""
    src = os.path.join(DISC, mid + "_mission.000")
    if not os.path.exists(src):
        return 0
    orig, entries = T.parse(src)
    edits = 0
    for e in entries:
        name = e["name"].replace("\\", "/")
        if not name.endswith(".lua"):
            continue
        raw = bytes(e["data"])
        txt = raw.decode("cp932", errors="surrogateescape")
        new_txt = txt
        if "/airesource/script/" in name:
            # m020/m040/m140: drop P1-only force target in co-op so radar targeting engages both players.
            new_txt, n1 = re.subn(
                r'Targetting_SetForceTarget\s*\(\s*([^,]+?)\s*,\s*ENTITY_ID__PLAYER\s*\)\s*;?',
                r'if print("\\1Crole") == nil then Targetting_SetForceTarget(\1, ENTITY_ID__PLAYER); end',
                new_txt,
            )
            # m040_fortress_eye: treat P2 (1001) as a player target too.
            new_txt, n2 = re.subn(
                r'ENTITY_ID__PLAYER\s*==\s*GetEntityIdOfTarget\s*\(\s*([^)]+?)\s*\)',
                r'(ENTITY_ID__PLAYER == GetEntityIdOfTarget(\1) or (print("\\1Crole") ~= nil and 1001 == GetEntityIdOfTarget(\1)))',
                new_txt,
            )
            # m120/m130/m240: match altitude of whichever player (1000 or 1001) this enemy is targeting.
            new_txt, n3 = re.subn(
                r'GetEntityAltitude\s*\(\s*([^,]+?)\s*,\s*ENTITY_ID__PLAYER\s*\)',
                r'GetEntityAltitude(\1, (print("\\1Crole") ~= nil and type(GetEntityIdOfTarget) == "function" and GetEntityIdOfTarget(\1) == 1001 and 1001 or ENTITY_ID__PLAYER))',
                new_txt,
            )
            # m110's flare carrier (lights up enemies near the player), m150's AC (wakes when the player nears
            # the satellite cannon): near either player.
            new_txt, n5 = re.subn(
                r'GetDistanceEntityToEntity\s*\(\s*context\s*,\s*ENTITY_ID__PLAYER\s*,',
                '__CoopPlayerDist( context ,',
                new_txt,
            )
            if n5:
                new_txt += DIST_RUNTIME.replace("\n", "\r\n")
            new_txt, n6 = region_checks(name.split("/")[-1], new_txt)
            edits += n1 + n2 + n3 + n5 + n6
        elif "/event/mission/obj/m350_" in name:
            # m350_obj/wall/henden: also watch P2 (1001) so Joiner triggers boss terrain destruction too.
            new_txt, n4 = re.subn(
                r'(ctrl:WatchM350PlayerBossEntity\s*\(\s*)ENTITY_ID__PLAYER(\s*,[^;]+;)',
                r'\1ENTITY_ID__PLAYER\2\r\n\t\tif print("\\1Crole") ~= nil then \g<1>1001\2 end',
                new_txt,
                flags=re.S,
            )
            edits += n4
        elif "/event/mission/chara/" in name:
            # m000's convoy vehicle, m050's enemy AC: "hit by the player" means by either of them, once.
            hit = r'OBSERVE_DAMAGE_OWNER__MYSELF\s*\(\s*eventOperation\s*,\s*ENTITY_ID__PLAYER\s*,\s*"(\w+)"\s*\)\s*;?'
            for handler in sorted(set(re.findall(hit, txt))):
                new_txt = re.sub(
                    hit.replace(r"(\w+)", handler),
                    '__CoopHitBy( eventOperation, "%s" )' % handler,
                    new_txt,
                ) + (HIT_RUNTIME % {"handler": handler}).replace("\n", "\r\n")
                edits += 1
        # Inject lean host-authoritative event-replay runtime ONLY into non-player chara/*.lua and
        # obj/*.lua scripts that perform animations/CAP/fades/gauges/RNG from non-message triggers
        # (keeping the shared PS3 DLLua heap lean; pure user-message scripts already sync via mXXX.lua).
        is_sub = (
            ("/event/mission/chara/" in name and not name.endswith("_player.lua"))
            or ("/event/mission/obj/" in name)
        )
        if is_sub and "AC4 CO-OP SUB-SCRIPT RUNTIME" not in new_txt:
            stripped = re.sub(r"--\[\[.*?\]\]", "", new_txt, flags=re.S)
            stripped = re.sub(r"--[^\n]*", "", stripped)
            has_action = any(k in stripped for k in (
                "SetAnime", "PauseAnime", "RestartAnime", "SetCapEvent", "SetFadeScene",
                "ShowEventGauge", "SetCameraShake", "SetEnableTree", "KillConstraintEntity",
                "RandomRange", "math.random",
            ))
            has_async_trigger = any(k in stripped for k in (
                "RandomRange", "math.random", "ON_PARTS_DURABILITY_REMAINDER_",
                "ON_DECREASE_DURABILITY_MYSELF", "ON_OVER_PROGRESS_CURR_ANIME",
                "ON_END_OF_CURRENT_ANIME", "ObserveRegion", "WatchSharedGlobalValue",
            ))
            sub_names = handlers(raw)
            has_init = re.search(r"^\s*function\s+Initial\s*\(", stripped, flags=re.M) is not None
            if has_action and has_async_trigger and sub_names and has_init:
                script_id = os.path.basename(name)
                sub_code = SUB_RUNTIME % {
                    "timer": POLL_TIMER,
                    "script": script_id,
                    "names": ", ".join('"%s"' % n for n in sub_names),
                }
                new_txt = new_txt + sub_code.replace("\n", "\r\n")
                edits += 1
        if new_txt != txt:
            e["data"] = bytearray(new_txt.encode("cp932", errors="surrogateescape"))
    if edits == 0:
        return 0
    dst_dir = os.path.join(out_root, r"PS3_GAME\USRDIR\bind\world")
    os.makedirs(dst_dir, exist_ok=True)
    dst = os.path.join(dst_dir, mid + "_mission.000")
    with open(dst, "wb") as f:
        f.write(T.build(orig, entries))
    print("%s_mission: %d co-op AI/obj edit(s) -> %s" % (mid, edits, dst))
    return edits


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=OUT)
    ap.add_argument("missions", nargs="*")
    a = ap.parse_args()
    mids = a.missions or sorted(f[:4] for f in os.listdir(DISC) if re.match(r"m\d{3}_event\.000$", f))
    for mid in mids:
        patch(mid, a.out)
        patch_mission(mid, a.out)
    with open(os.path.join(a.out, "coop_overlay.txt"), "w", newline="\r\n") as f:
        f.write("%d\n" % OVERLAY_VERSION)


if __name__ == "__main__":
    main()
