-- Runs one patched mission script against a mock of the game's Lua engine, as host, join and without
-- co-op, and compares what the script asked the engine to do. Started by run_tests.py with Lua 5.0:
--   lua50 lua_runtime_test.lua <common dir> <patched script> <disc script> <mission> <mock_engine.lua>
local COMMON, PATCHED, DISC, MISSION, MOCK = arg[ 1 ], arg[ 2 ], arg[ 3 ], arg[ 4 ], arg[ 5 ]
local real_print, real_dofile, real_random = print, dofile, math.random
local failures = 0
local steps = 0
debug.sethook( function()
	steps = steps + 1
	if steps > 60 then io.stderr:write( MISSION .. ": stuck\n" .. debug.traceback() .. "\n" ); os.exit( 1 ) end
end, "", 10000000 )
local function fail( s ) failures = failures + 1; io.stderr:write( MISSION .. ": " .. s .. "\n" ) end

local mock = assert( loadfile( MOCK ) )()
mock.fail, mock.common = fail, COMMON
local new_copy, call, isquery = mock.new_copy, mock.call, mock.isquery
local function initial( C ) return call( C, "Initial" ) end
local function has( list, pat )
	local n = 0
	for _, s in ipairs( list ) do if string.find( s, pat ) then n = n + 1 end end
	return n
end
-- what a script does for player 1 only: the second player's extra calls and the runtime's own timers out
local function without_p2( trace )
	local out, drop = {}, false
	-- (a distance watch is a pair and the handler registered for that pair)
	for line in string.gfind( trace, "[^\n]+" ) do
		if drop then drop = false
		elseif string.find( line, "^WatchEntityPairRelation|1001|" ) then drop = true
		elseif not string.find( line, "|1001" ) and not string.find( line, "Coop" ) and not string.find( line, "^SetTimer|49[1-5]|" ) then
			table.insert( out, line )
		end
	end
	return table.concat( out, "\n" )
end

-- a handler's calls without the watches it makes for the second player and the messages to that body's
-- own script (the host's business alone), but with what it does to them
local function without_p2_watches( trace )
	local out, drop = {}, false
	for line in string.gfind( trace, "[^\n]+" ) do
		if drop then drop = false
		elseif string.find( line, "^WatchEntityPairRelation|1001|" ) then drop = true
		elseif not string.find( line, "^Regist%w+|[^\n]*|1001" ) and not string.find( line, "^SendMessageToEntity|1001" ) then table.insert( out, line ) end
	end
	return table.concat( out, "\n" )
end

local function sorted( trace )
	local t = {}
	for line in string.gfind( trace, "[^\n]+" ) do table.insert( t, line ) end
	table.sort( t )
	return table.concat( t, "\n" )
end
local function same( what, got, want )
	if got == want then return end
	local g, w = {}, {}
	for line in string.gfind( got, "[^\n]+" ) do table.insert( g, line ) end
	for line in string.gfind( want, "[^\n]+" ) do table.insert( w, line ) end
	for i = 1, math.max( table.getn( g ), table.getn( w ) ) do
		if g[ i ] ~= w[ i ] then
			return fail( what .. ", at call " .. i .. ": " .. tostring( g[ i ] ) .. "  instead of  " .. tostring( w[ i ] ) )
		end
	end
end

-- the method names this script and the shared includes use
local names, seen = { "DeleteAllHandle" }, { DeleteAllHandle = true }
for _, p in ipairs( { PATCHED, COMMON .. "/event/include/msgmacro.lua" } ) do
	local h = assert( io.open( p, "rb" ) )
	local text = h:read( "*a" )
	h:close()
	for k in string.gfind( text, "[%w_]+%s*:%s*([%w_]+)%s*%(" ) do
		if not seen[ k ] then seen[ k ] = true; table.insert( names, k ) end
	end
end

local handlers, replays, mirrored, far_checks, p2_watches = 0, 0, 0, 0, 0
for _, shape in ipairs( { "table", "function" } ) do
	local mtab = shape == "table" and names or nil

	-- 1. without co-op: exactly the disc's script
	local a = new_copy( PATCHED, nil, "1", 11, nil, mtab )
	local b = new_copy( DISC, nil, "1", 11, nil, mtab )
	local ta, oka, ea = initial( a )
	local tb, okb, eb = initial( b )
	if not okb then fail( "disc Initial fails under the mock: " .. tostring( eb ) ) end
	if ta ~= tb or oka ~= okb then fail( "solo: Initial differs from the disc script" ) end
	local at_start = {}
	for _, h in ipairs( b.regs ) do table.insert( at_start, h ) end
	for _, h in ipairs( at_start ) do
		local x = call( a, h, 1, 2, 3 )
		local y = call( b, h, 1, 2, 3 )
		if x ~= y then fail( "solo: " .. h .. " differs from the disc script" ) end
	end

	-- 2. the host's two copies. Both run Initial while their body is being built; the second player's
	-- body stands only after both.
	local host = new_copy( PATCHED, "host", "1", 11, nil, mtab )
	local host2 = new_copy( PATCHED, "host", "2", 11, nil, mtab )
	local th, okh, eh = initial( host )
	if not okh then fail( "host Initial: " .. tostring( eh ) ) end
	same( "host: Initial differs from the disc script", without_p2( th ), without_p2( tb ) )
	host2.building = true
	local th2, okh2, eh2 = initial( host2 )
	if not okh2 then fail( "host copy 2 Initial: " .. tostring( eh2 ) ) end
	same( "host copy 2: Initial differs from the disc script", without_p2( th2 ), without_p2( tb ) )
	if string.find( th .. th2, "|1001" ) then fail( "host: Initial acts on the second player, who is not there yet" ) end
	if string.find( th2, "Coop" ) then fail( "host copy 2 registers something of the runtime's" ) end

	-- 3. the second copy: OnMissionStart runs as the first copy's does while its body is being built, and
	-- nothing runs afterwards
	local starts = {}
	for h in string.gfind( tb, "RegistHandle|[^\n]*\"(OnMissionStart[%w_]*)\"" ) do table.insert( starts, h ) end
	local disc = new_copy( DISC, nil, "1", 11, nil, mtab )
	initial( disc )
	for _, h in ipairs( starts ) do
		same( "host copy 2: " .. h, without_p2( ( call( host2, h, 1, 2, 3 ) ) ), without_p2( ( call( disc, h, 1, 2, 3 ) ) ) )
	end
	host2.building, host2.published = false, {}
	for _, h in ipairs( at_start ) do
		if not string.find( h, "^__Coop" ) and call( host2, h, 1, 2, 3 ) ~= "" then fail( "host copy 2 runs " .. h .. " during the mission" ) end
	end
	if table.getn( host2.published ) ~= 0 then fail( "host copy 2 publishes during the mission" ) end

	-- 4. the join: Initial, then nothing of its own
	local events = {}
	local join = new_copy( PATCHED, "join", "1", 11, events, mtab )
	local join2 = new_copy( PATCHED, "join", "2", 11, {}, mtab )
	local tj, okj, ej = initial( join )
	if not okj then fail( "join Initial: " .. tostring( ej ) ) end
	-- (m320's Initial calls a handler itself: the join makes that call with the host's first events)
	for _, p in ipairs( host.published ) do table.insert( events, p.call ) end
	if has( join.regs, "^__CoopPoll$" ) ~= 1 then fail( "join: the poll timer did not start" ) end
	if table.getn( events ) > 0 then tj = tj .. "\n" .. call( join, "__CoopPoll" ) end
	same( "join: Initial differs from the disc script", sorted( without_p2( tj ) ), sorted( without_p2( tb ) ) )
	local tj2, okj2 = initial( join2 )
	if not okj2 or string.find( tj2, "Coop" ) then fail( "join copy 2: Initial" ) end

	-- 5. once the second body stands: the effects of Initial and OnMissionStart on the player for the
	-- second one (both machines), and the same watches for them, each in its event-handle group (host)
	local EFFECT = { SetEnablePA = 1, SetEnableSfxPAState = 1, SetDamageAltitude = 1, EnablePAEnergySupply = 1, SetEnableImmortal = 1 }
	local function wanted( trace, watches )
		local out, group, lines = {}, "0", {}
		for line in string.gfind( trace, "[^\n]+" ) do table.insert( lines, line ) end
		for n, line in ipairs( lines ) do
			local _, _, k, rest = string.find( line, "^([%w_]+)|?(.*)$" )
			local line2 = string.gsub( line, "|1000", "|1001" )
			if string.find( line, "Coop" ) then k = "" end
			local far = string.find( ( k == "WatchEntityPairRelation" and lines[ n + 1 ] or line ), "|99999|" )
			if k == "SetEventHandleGroup" then group = rest
			elseif EFFECT[ k ] and string.find( line, "^[%w_]+|1000" ) then table.insert( out, line2 )
			elseif watches and not far then
				-- (the handler of a distance watch: its 1000 is a distance)
				if n > 1 and string.find( lines[ n - 1 ], "^WatchEntityPairRelation|1000" ) then table.insert( out, group .. ": " .. line )
				elseif ( k == "RegistRegionObserver" or k == "RegistHandle" or k == "WatchEntityPairRelation" ) and line2 ~= line then
					table.insert( out, group .. ": " .. line2 )
				end
			end
		end
		table.sort( out )
		return table.concat( out, "\n" )
	end
	local function got( trace )
		local out, group = {}, "0"
		for line in string.gfind( trace, "[^\n]+" ) do
			local _, _, k, rest = string.find( line, "^([%w_]+)|?(.*)$" )
			if k == "SetEventHandleGroup" then group = rest
			elseif EFFECT[ k ] then table.insert( out, line )
			elseif string.find( line, "|1001|1001|\"__CoopFallbackDead\"" ) then has_fallback = true
			elseif not string.find( line, "Coop" ) and not string.find( line, "^SetTimer|49" ) then table.insert( out, group .. ": " .. line ) end
		end
		if group ~= "0" then fail( "the event-handle group stays at " .. group ) end
		table.sort( out )
		return table.concat( out, "\n" )
	end
	local function start_both( role )
		local C = new_copy( PATCHED, role, "1", 11, {}, mtab )
		local t = initial( C )
		if role == "host" then for _, h in ipairs( starts ) do t = t .. "\n" .. call( C, h, 1, 2, 3 ) end end
		return C, t
	end
	has_fallback = false
	for _, role in ipairs( { "host", "join" } ) do
		local C, t = start_both( role )
		if string.find( t, "|1001" ) then fail( role .. ": acts on the second player before that body stands" ) end
		if got( call( C, "__CoopSecondPlayer" ) ) ~= "" then fail( role .. ": second player's part ran without the body" ) end
		C.p2 = true
		local have, want = got( call( C, "__CoopSecondPlayer" ) ), wanted( t, role == "host" )
		if have ~= want then fail( role .. ": the second player's part is\n" .. have .. "\ninstead of\n" .. want ) end
		for _ in string.gfind( want, "[^\n]+" ) do mirrored = mirrored + 1 end
		if got( call( C, "__CoopSecondPlayer" ) ) ~= "" then fail( role .. ": the second player's part ran twice" ) end
	end
	if not has_fallback and not string.find( tb, "|1000|1000|\"[%w_]*Dead[%w_]*\"" ) then fail( "nobody watches the second player's death" ) end
	-- a group that is deleted takes the waiting watches with it
	do
		local C, t = start_both( "host" )
		C.eo:DeleteAllHandle()
		C.p2 = true
		local have = got( call( C, "__CoopSecondPlayer" ) )
		if have ~= wanted( t, false ) then fail( "after DeleteAllHandle the second player is still watched:\n" .. have ) end
	end

	-- 6. what the second player sets off runs once, and uses up player 1's watch of the same thing
	for n = 1, 200 do
		local C = start_both( "host" )
		C.p2 = true
		call( C, "__CoopSecondPlayer" )
		C.p2_dist, C.published = 1000000, {}
		local one, two = {}, {}
		for _, w in ipairs( C.watches ) do table.insert( w.player == 1001 and two or one, w ) end
		if table.getn( one ) ~= table.getn( two ) then fail( "player 1 has " .. table.getn( one ) .. " one-time watches, player 2 " .. table.getn( two ) ); break end
		if one[ n ] == nil then break end
		local count = 1
		if one[ n ].name ~= two[ n ].name then fail( "watch " .. n .. ": " .. one[ n ].name .. " / " .. two[ n ].name ) end
		p2_watches = p2_watches + 1
		C.result = true
		call( C, two[ n ].proxy )
		if table.getn( C.published ) ~= 0 then fail( "watch " .. two[ n ].name .. " of the second player runs after the mission's result" ) end
		C.result = false
		call( C, two[ n ].proxy )
		if table.getn( C.published ) ~= count then fail( "watch " .. two[ n ].name .. ": published " .. table.getn( C.published ) .. " times" ) end
		call( C, two[ n ].proxy )
		call( C, one[ n ].proxy )
		if table.getn( C.published ) ~= count then fail( "watch " .. two[ n ].name .. " runs again" ) end
		for m, w in ipairs( one ) do
			if m ~= n then
				local before = table.getn( C.published )
				if w.name ~= "__CoopFallbackDead" then
					call( C, w.proxy )
					if table.getn( C.published ) ~= before + 1 then fail( "watch " .. two[ n ].name .. " used up " .. w.name .. " as well" ) end
				end
			end
		end
	end
	for _, C in ipairs( { host, join } ) do
		C.p2 = true
		call( C, "__CoopSecondPlayer" )
	end
	host.published = {}

	-- 7. every registered handler: runs and is published on the host, does nothing on the join by itself,
	-- and the replay asks the join's engine for the same things with the host's query results
	host.rnd, join.rnd = 101, 5003  -- each machine's engine would answer its own way from here on
	local list, i = {}, 1
	for _, h in ipairs( host.regs ) do list[ table.getn( list ) + 1 ] = h end
	local done = {}
	while list[ i ] ~= nil and i < 400 do
		local h = list[ i ]
		i = i + 1
		if not done[ h ] and not string.find( h, "^__Coop" ) then
			done[ h ] = true
			-- "far from X" holds only while the second player is far too
			if string.find( h, "^OnFar_" ) and string.find( tb, "WatchEntityPairRelation|1000|%d+\nRegistHandle|[^\n]*\"" .. h .. "\"|%-1" ) then
				host.p2_dist, host.published = 1, {}
				if call( host, h, 1, 2, 3 ) ~= "" or table.getn( host.published ) ~= 0 then fail( h .. " ran with the second player near" ) end
				far_checks = far_checks + 1
			end
			host.p2_dist = 1000000
			for _, diff in ipairs( { 1, 0 } ) do
				host.env.AC4_DifficultyIsNormal, join.env.AC4_DifficultyIsNormal = diff, 1
				host.published = {}
				local t, ok, err = call( host, h, 1, 2, 3 )
				if table.getn( host.published ) ~= 1 then
					fail( "host: " .. h .. " was published " .. table.getn( host.published ) .. " times" )
				else
					handlers = handlers + 1
					local own = call( join, h, 1, 2, 3 )
					if own ~= "" then fail( "join: " .. h .. " ran by itself: " .. own ) end
					table.insert( events, host.published[ 1 ].call )
					join.logs = {}
					local r = call( join, "__CoopPoll" )
					-- (the replay ends with the poll timer's own registration)
					r = string.gsub( r, "\nSetEventHandleGroup|0(\nSetTimer|491|[^\n]*\n[^\n]*)\nSetEventHandleGroup|%d+$", "%1" )
					r = string.gsub( r, "\n?SetTimer|491|[^\n]*\nRegistHandle[^\n]*__CoopPoll[^\n]*$", "" )
					r = string.gsub( r, "^SetTimer|491|[^\n]*\nRegistHandle[^\n]*__CoopPoll[^\n]*$", "" )
					t = without_p2_watches( t )
					-- (the join keeps its handles: deleting them all would stop the object scripts' polling)
					t = string.gsub( string.gsub( "\n" .. t, "\nDeleteAllHandleExceptFor|[^\n]*", "" ), "\nDeleteAllHandle(\n?)$", "%1" )
					t = string.gsub( t, "\nDeleteAllHandle\n", "\n" )
					-- (after which the host starts the runtime's own timer again)
					t = string.gsub( t, "\nSetTimer|493|[^\n]*\nRegistHandle[^\n]*__CoopSecondPlayer[^\n]*", "" )
					t = string.gsub( t, "^\n", "" )
					if r ~= t then fail( "replay of " .. h .. " differs:\nHOST\n" .. t .. "\nJOIN\n" .. r ) end
					replays = replays + 1
					if ok and has( join.logs, "failed" ) > 0 then fail( "replay of " .. h .. ": " .. table.concat( join.logs, "; " ) ) end
					if has( join.logs, "query%(ies%) here" ) > 0 then fail( h .. ": " .. table.concat( join.logs, "; " ) ) end
				end
			end
			for _, more in ipairs( host.regs ) do if not done[ more ] then table.insert( list, more ) end end
		end
	end
end
real_print( string.format( "%s: %d handler run(s), %d replay(s), %d thing(s) done for the second body, %d far watch(es), %d watch(es) of the second player, %d failure(s)",
	MISSION, handlers, replays, mirrored, far_checks, p2_watches, failures ) )
os.exit( failures > 0 and 1 or 0 )
