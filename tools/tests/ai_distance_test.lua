-- The AI scripts that measure the distance to the player (coop_patch.py DIST_RUNTIME): without co-op they
-- decide what the disc's script decides; in co-op the nearer player counts, and one who is not there does
-- not. Started by run_tests.py with Lua 5.0:
--   lua50 ai_distance_test.lua <common dir> <patched script> <disc script> <name>
local COMMON, PATCHED, DISC, NAME = arg[ 1 ], arg[ 2 ], arg[ 3 ], arg[ 4 ]
local FAR = 99999999
local failures, cases = 0, 0
local function check( what, got, want )
	cases = cases + 1
	if got ~= want then failures = failures + 1; io.stderr:write( NAME .. ": " .. what .. ": " .. tostring( got ) .. " instead of " .. tostring( want ) .. "\n" ) end
end

-- p1, p2: distance to each entity from player 1 and 2 (a table, or one number for all; nil: not there)
local function run( path, role, p1, p2 )
	local env, picked = {}, nil
	setmetatable( env, { __index = _G } )
	env.dofile = function( p )
		local _, _, rest = string.find( string.gsub( p, "\\", "/" ), "common/+(.*)$" )
		local f = assert( loadfile( COMMON .. "/" .. rest ) )
		setfenv( f, env )
		return f()
	end
	env.RegistInitializeFuncitonName = function() end
	env.print = function( s ) if s == "\1Crole" then return role end end
	env._G = env
	local f = assert( loadfile( path ) )
	setfenv( f, env )
	f()
	-- after the includes, which define some of these
	local function dist( of, id ) if of == nil then return FAR end if type( of ) == "table" then return of[ id ] or 5000 end return of end
	env.GetDistanceEntityToEntity = function( _, who, id ) return dist( who == 1000 and p1 or who == 1001 and p2 or nil, id ) end
	env.IsEntityExist = function() return true end
	env.GetToTargetDistance = function() return 5000 end
	local switch = 0
	env.GetGlobalValue = function() return switch end
	env.ModifyGlobalValue = function( _, _, v ) switch = v end
	env.Targetting_CatchUpWithConeInSidePriority = function( _, _, _, id ) picked = id end
	for _, n in ipairs( { "Targetting_CatchUpWithConeInSide", "Op_Nothing", "Op_KeepDist", "Op_RoundRear", "SetTimeLengthJump", "LogAI", "OperationIdentifier" } ) do
		env[ n ] = function() end
	end
	env.Move( {} )
	if picked ~= nil then return picked, env end
	return switch, env
end

local _, e = run( DISC, nil, 5000, nil )
if e.CONST__ENEMY_ENTITY_LIST ~= nil then -- the flare carrier
	local first, a, b = e.CONST__ENEMY_ENTITY_LIST[ 1 ], e.CONST__ENEMY_ENTITY_LIST[ 5 ], e.CONST__ENEMY_ENTITY_LIST[ 9 ]
	local near_a, near_b = { [ a ] = 200 }, { [ b ] = 100 }
	for _, p1 in ipairs( { 5000, near_a, near_b } ) do
		check( "solo as on the disc", run( PATCHED, nil, p1, near_b ), run( DISC, nil, p1, nil ) )
		for _, role in ipairs( { "host", "join" } ) do check( "player 2 not there", run( PATCHED, role, p1, nil ), run( DISC, nil, p1, nil ) ) end
	end
	for _, role in ipairs( { "host", "join" } ) do
		check( "both far", run( PATCHED, role, 5000, 5000 ), first )
		check( "only player 2 near", run( PATCHED, role, 5000, near_b ), b )
		check( "both near, player 2 nearer", run( PATCHED, role, near_a, near_b ), b )
		check( "both near, player 1 nearer", run( PATCHED, role, near_b, near_a ), b )
	end
else -- the AC at the satellite cannon
	for _, p1 in ipairs( { 5000, 600, 599, 10 } ) do
		check( "solo as on the disc", run( PATCHED, nil, p1, 10 ), run( DISC, nil, p1, nil ) )
		for _, role in ipairs( { "host", "join" } ) do check( "player 2 not there", run( PATCHED, role, p1, nil ), run( DISC, nil, p1, nil ) ) end
	end
	for _, role in ipairs( { "host", "join" } ) do
		check( "both far", run( PATCHED, role, 5000, 600 ), 0 )
		check( "only player 2 near", run( PATCHED, role, 5000, 599 ), 1 )
		check( "only player 1 near", run( PATCHED, role, 599, 5000 ), 1 )
	end
end
print( NAME .. ": " .. cases .. " case(s), " .. failures .. " failure(s)" )
os.exit( failures == 0 and 0 or 1 )
