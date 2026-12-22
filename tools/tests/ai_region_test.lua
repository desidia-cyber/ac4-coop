-- The AI scripts that ask whether the player is in an area (coop_patch.py REGION_CHECKS). The patched
-- script must do exactly what the disc's script does when that is told where the right player is: both
-- of them ("any"), the targeted one ("target"), or for m120's missile ships the one in the ship's own
-- zones; and player 1 alone while there is no second player. Started by run_tests.py with Lua 5.0:
--   lua50 ai_region_test.lua <common dir> <patched script> <disc script> <name> <zone>=<mode> ...
local COMMON, PATCHED, DISC, NAME = arg[ 1 ], arg[ 2 ], arg[ 3 ], arg[ 4 ]
local ROUNDS = 3000
local failures, runs, asked = 0, 0, {}
local mode_of, zones = {}, {}
for i = 5, table.getn( arg ) do
	local _, _, z, m = string.find( arg[ i ], "^([%w_]+)=(%w+)$" )
	mode_of[ z ] = m; table.insert( zones, z )
end

-- a number that depends on the seed and on what is asked, the same for both scripts
local seed = 0
local function num( s, mod )
	local h = seed
	for i = 1, string.len( s ) do h = math.mod( h * h + 31 * string.byte( s, i ) + 7, 1000003 ) end
	return math.mod( math.floor( h / 7 ), mod )
end
local function text( v ) if type( v ) == "table" then return "T" end return tostring( v ) end

local function open( path )
	local e = {}
	setmetatable( e, { __index = _G } )
	e._G = e
	e.dofile = function( p )
		local _, _, rest = string.find( string.gsub( p, "\\", "/" ), "common/+(.*)$" )
		local f = assert( loadfile( COMMON .. "/" .. rest ) ); setfenv( f, e ); return f()
	end
	e.RegistInitializeFuncitonName = function() end
	local f = assert( loadfile( path ) ); setfenv( f, e ); f()
	return e
end
local disc, patched = open( DISC ), open( PATCHED )

-- the script's own functions of the context, and every function they call: engine or include, recorded
local own, called = {}, {}
do
	local f = assert( io.open( DISC, "rb" ) ); local src = f:read( "*a" ); f:close()
	local list = {}
	for n in string.gfind( src, "function%s+([%a_][%w_]*)%s*%(" ) do own[ n ] = true end
	for n in string.gfind( src, "function%s+([%a_][%w_]*)%s*%(%s*context%s*%)" ) do if n ~= "InitialSetup" then table.insert( list, n ) end end
	for n in string.gfind( src, "([%a_][%w_]*)%s*%(" ) do if not own[ n ] then called[ n ] = true end end
	own = list
end
for _, n in ipairs( { "function", "if", "and", "or", "not", "elseif", "while", "return", "for", "in", "dofile", "RegistInitializeFuncitonName", "PlayerIsInRegion", "EntityIsInRegion", "GetEntityIdOfTarget", "print" } ) do called[ n ] = nil end

local where, target, there, me = {}, 1000, nil, 1
local trace
local function wire( e )
	for n in pairs( called ) do
		local name = n
		if type( _G[ name ] ) ~= "function" then
			e[ name ] = function( ... )
				local s = name
				for i = 1, arg.n do s = s .. "|" .. text( arg[ i ] ) end
				if string.find( name, "^Is" ) or string.find( name, "IsLocked" ) then return num( s, 2 ) == 1 end
				if name == "GetCommonParam" then return me end
				if string.find( name, "GlobalValue$" ) and string.find( name, "^Get" ) then return num( s, 3 ) end
				if string.find( name, "Altitude" ) and string.find( name, "^Get" ) then return num( s, 900 ) - 400 end
				if string.find( name, "ApRate" ) then return num( s, 101 ) / 100 end
				if string.find( name, "^Get" ) or string.find( name, "^Random" ) then return num( s, 1200 ) end
				table.insert( trace, s )
			end
		end
	end
	e.GetEntityIdOfTarget = function() return target end
	e.print = function( s ) if string.find( s, "^\1Cp2in\2" .. string.gsub( NAME, "%.", "%%." ) .. " %a+$" ) then return there end end
end
wire( disc ); wire( patched )
local AI = {}
local context = { GetAiContext = function() return AI end, Complete = function() table.insert( trace, "Complete" ) end }
local function inside( who, id ) return where[ who ] ~= nil and id ~= nil and where[ who ][ id ] == true end
patched.EntityIsInRegion = function( ai, who, id )
	if ai ~= AI then error( "EntityIsInRegion without the AI context" ) end
	return inside( who, id )
end
patched.PlayerIsInRegion = function( _, id ) return inside( 1000, id ) end

-- the other way round: what the disc's script is to be told
local by_id = {}
for _, z in ipairs( zones ) do if disc[ z ] ~= nil then by_id[ disc[ z ] ] = z end end
local function ship_of( who )
	local best
	for _, z in ipairs( zones ) do
		local _, _, k = string.find( z, "TRIGGER_(%d)_" )
		if k ~= nil and inside( who, disc[ z ] ) and ( best == nil or tonumber( k ) < best ) then best = tonumber( k ) end
	end
	return best
end
disc.PlayerIsInRegion = function( _, id )
	if id == nil then return false end
	local z = by_id[ id ]
	asked[ z ] = true
	if there == nil then return inside( 1000, id ) end
	local m = mode_of[ z ]
	if m == "any" then return inside( 1000, id ) or inside( 1001, id ) end
	if m == "target" then return inside( target == 1001 and 1001 or 1000, id ) end
	if ship_of( 1000 ) ~= me and ship_of( 1001 ) == me then return inside( 1001, id ) end
	return inside( 1000, id )
end

local function run( e, f )
	trace = {}
	local ok, err = pcall( e[ f ], context )
	if not ok then
		if e == patched and string.find( tostring( err ), "Coop" ) then return "ERROR " .. err end
		table.insert( trace, "error" )
	end
	return table.concat( trace, "\n" )
end
local acts = {}
for round = 1, ROUNDS do
	for _, f in ipairs( own ) do
		seed = round * 7919
		where = { [ 1000 ] = {}, [ 1001 ] = {} }
		for i, z in ipairs( zones ) do
			-- each player in none, one or a few of the zones
			for _, who in ipairs( { 1000, 1001 } ) do
				if disc[ z ] ~= nil and num( who .. z, table.getn( zones ) + 1 ) == 0 then where[ who ][ disc[ z ] ] = true end
			end
		end
		target = ( { 1000, 1001, 0, 1001 } )[ math.mod( round, 4 ) + 1 ]
		me = num( "me", 8 )
		there = nil
		if math.mod( round, 5 ) ~= 0 then there = "1" end
		local want, got = run( disc, f ), run( patched, f )
		runs = runs + 1
		acts[ want ] = true
		if want ~= got then
			failures = failures + 1
			if failures < 4 then io.stderr:write( NAME .. " " .. f .. " round " .. round .. " target " .. target .. " there " .. tostring( there ) .. "\n  want " .. string.gsub( want, "\n", "\n       " ) .. "\n  got  " .. string.gsub( got, "\n", "\n       " ) .. "\n" ) end
		end
	end
end
for _, z in ipairs( zones ) do
	if disc[ z ] ~= nil and not asked[ z ] then failures = failures + 1; io.stderr:write( NAME .. ": " .. z .. " was never asked for\n" ) end
end
local n = 0
for _ in pairs( acts ) do n = n + 1 end
if n < 2 then failures = failures + 1; io.stderr:write( NAME .. ": the script always did the same\n" ) end
print( NAME .. ": " .. runs .. " run(s), " .. n .. " different outcomes, " .. failures .. " failure(s)" )
os.exit( failures == 0 and 0 or 1 )
