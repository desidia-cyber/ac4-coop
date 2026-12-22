-- Runs one patched object script (chara/obj) against the mock engine as host and join: every handler
-- runs and is published on the host, does nothing on the join by itself, and its replay there asks the
-- engine for the same things. Started by run_tests.py with Lua 5.0:
--   lua50 lua_object_test.lua <common dir> <patched script> <name> <mock_engine.lua>
local COMMON, PATCHED, NAME, MOCK = arg[ 1 ], arg[ 2 ], arg[ 3 ], arg[ 4 ]
local failures, handlers = 0, 0
local function fail( s ) failures = failures + 1; io.stderr:write( NAME .. ": " .. s .. "\n" ) end
local mock = assert( loadfile( MOCK ) )()
mock.fail, mock.common = fail, COMMON
local call = mock.call

-- what the poll timer's registration leaves in a trace; it must not be in one of the script's groups
local function without_poll( trace )
	local out, group, poll_group = {}, "0", nil
	for line in string.gfind( trace, "[^\n]+" ) do
		local _, _, g = string.find( line, "^SetEventHandleGroup|(.*)$" )
		if g ~= nil then group = g end
		if string.find( line, "^SetTimer|491|" ) then poll_group = group
		elseif not string.find( line, "^RegistHandle.*__CoopSubPoll" ) then table.insert( out, line ) end
	end
	return table.concat( out, "\n" ), poll_group
end
-- a group that is switched back at once means nothing
local function tidy( trace, first_group )
	local out, group, set = {}, first_group, first_group
	for line in string.gfind( trace, "[^\n]+" ) do
		local _, _, g = string.find( line, "^SetEventHandleGroup|(.*)$" )
		if g ~= nil then group = g
		elseif not string.find( line, "^DeleteAllHandle$" ) and not string.find( line, "^DeleteAllHandleExceptFor|" ) then
			if group ~= set then table.insert( out, "SetEventHandleGroup|" .. group ); set = group end
			table.insert( out, line )
		end
	end
	return table.concat( out, "\n" ), group
end

-- the engine's shape: one plain table of methods, with every name the scripts use
local names, seen = {}, {}
for _, p in ipairs( { PATCHED, COMMON .. "/event/include/msgmacro.lua", COMMON .. "/event/include/misc.lua", COMMON .. "/event/include/inlfunc.lua" } ) do
	local f = assert( io.open( p, "rb" ) )
	for m in string.gfind( f:read( "*a" ), "[:%.]%s*([%a_][%w_]*)%s*%(" ) do
		if not seen[ m ] then seen[ m ] = true; table.insert( names, m ) end
	end
	f:close()
end
local host = mock.new_copy( PATCHED, "host", nil, 11, nil, names )
local join = mock.new_copy( PATCHED, "join", nil, 5003, nil, names )
call( host, "Initial" )
local _, ok, err = call( join, "Initial" )
if not ok then fail( "Initial: " .. tostring( err ) ) end
host.rnd, join.rnd = 101, 5003
local list, done, i = {}, {}, 1
for _, h in ipairs( host.regs ) do table.insert( list, h ) end
local group_h, group_j = "0", "0"
while list[ i ] ~= nil and i < 400 do
	local h = list[ i ]
	i = i + 1
	if not done[ h ] and not string.find( h, "^__Coop" ) and host.env.__COOP_SRT.orig[ h ] ~= nil then
		done[ h ] = true
		handlers = handlers + 1
		host.published = {}
		local t, ok1 = call( host, h, 1, 2, 3 )
		if table.getn( host.published ) ~= 1 then
			fail( h .. " was published " .. table.getn( host.published ) .. " times" )
		else
			local own = call( join, h, 1, 2, 3 )
			if own ~= "" then fail( h .. " ran by itself on the join: " .. own ) end
			table.insert( join.events, host.published[ 1 ].call )
			join.logs = {}
			local r, ok2, err2 = call( join, "__CoopSubPoll" )
			if not ok2 then fail( "polling: " .. tostring( err2 ) ) end
			if string.find( "\n" .. r, "\nDeleteAllHandle\n" ) or string.find( r, "DeleteAllHandleExceptFor" ) then
				fail( h .. " deletes the join's polling timers" )
			end
			local poll_group
			r, poll_group = without_poll( r )
			if poll_group ~= "0" then fail( h .. ": the polling timer is in group " .. tostring( poll_group ) ) end
			t, group_h = tidy( t, group_h )
			r, group_j = tidy( r, group_j )
			if t ~= r then fail( "replay of " .. h .. " differs:\nHOST\n" .. t .. "\nJOIN\n" .. r ) end
			if ok1 then for _, l in ipairs( join.logs ) do fail( h .. ": " .. l ) end end
		end
		for _, more in ipairs( host.regs ) do if not done[ more ] then table.insert( list, more ) end end
	end
end
print( string.format( "%s: %d handler(s), %d failure(s)", NAME, handlers, failures ) )
os.exit( failures > 0 and 1 or 0 )
