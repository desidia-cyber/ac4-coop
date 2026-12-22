-- A mock of the game's Lua engine for lua_runtime_test.lua and lua_object_test.lua: M.new_copy loads a
-- script with globals of its own, records what it asks the engine to do, and answers its questions
-- with pseudo-random values. The caller sets M.fail (a function) and M.common (the disc's common dir).
local M = {}
local QUERY = { "^Get", "^Is", "^Difficulty", "^Random" }
function M.isquery( k )
	for _, p in ipairs( QUERY ) do if string.find( k, p ) then return true end end
	return false
end

-- one script copy: its own globals, as the game gives every copy its own Lua state
function M.new_copy( path, role, who, seed, events, method_table )
	local C = { trace = {}, regs = {}, logs = {}, published = {}, events = events or {}, watches = {} }
	local env = {}
	for k, v in pairs( _G ) do env[ k ] = v end
	env._G = env
	env.math = {}
	for k, v in pairs( math ) do env.math[ k ] = v end
	env.math.mod = env.math.mod or math.fmod
	C.rnd = seed
	local function random() C.rnd = math.mod( C.rnd * 137 + 61, 9973 ); return C.rnd end
	env.math.random = function( a, b )
		local v = random()
		if a == nil then return v / 9973 end
		if b == nil then a, b = 1, a end
		return a + math.mod( v, b - a + 1 )
	end
	env.AC4_DifficultyIsNormal = 1
	local function show( v )
		if type( v ) == "userdata" then return "eo" end
		if type( v ) == "string" then return string.format( "%q", v ) end
		return tostring( v )
	end
	local eo = newproxy( true )
	local mt = getmetatable( eo )
	-- the objects some getters hand out (the shared-value manager, another object's event interface)
	local object = newproxy( true )
	local made = {}
	local function method( k )
		if made[ k ] then return made[ k ] end
		made[ k ] = function( ... )
			if arg[ 1 ] ~= eo and arg[ 1 ] ~= object then M.fail( "method " .. k .. " called without its object" ) end
			if M.isquery( k ) then
				if string.find( k, "Manager$" ) or string.find( k, "Interface$" ) or string.find( k, "Ctrl$" ) then return object end
				if string.find( k, "^Is" ) then return math.mod( random(), 2 ) == 1 end
				if arg[ 2 ] == 1001 and C.p2_dist ~= nil then return k == "GetApRateOfAC" and 1 or C.p2_dist end
				if k == "GetApRateOfAC" then return math.mod( random(), 100 ) / 100 end
				return math.mod( random(), 7 )
			end
			-- a watch with a function of its own stands for the handler it calls
			local handler_of = env.__COOP_RT and env.__COOP_RT.handler_of or {}
			for i = 2, arg.n do
				if handler_of[ arg[ i ] ] then
					local player = 1000
					for j = 2, arg.n do if arg[ j ] == 1001 then player = 1001 end end
					if C.pair_player ~= nil then player = C.pair_player end
					table.insert( C.watches, { proxy = arg[ i ], name = handler_of[ arg[ i ] ], player = player } )
					arg[ i ] = handler_of[ arg[ i ] ]
				end
			end
			-- (a distance watch names its two entities first and its handler in the next call)
			C.pair_player = nil
			if k == "WatchEntityPairRelation" then C.pair_player = arg[ 2 ] end
			local s = k
			for i = 2, arg.n do s = s .. "|" .. show( arg[ i ] ) end
			table.insert( C.trace, s )
			-- the function names handed over are the script's handlers
			if string.find( k, "^Regist" ) then
				for i = 2, arg.n do
					if type( arg[ i ] ) == "string" and type( env[ arg[ i ] ] ) == "function" then
						table.insert( C.regs, arg[ i ] )
					end
				end
			end
		end
		return made[ k ]
	end
	if method_table then
		-- the game's shape: a plain table of methods; every name the scripts use is in it
		mt.__index = {}
		setmetatable( mt.__index, { __index = function( _, k ) return nil end } )
		for _, k in ipairs( method_table ) do mt.__index[ k ] = method( k ) end
	else
		mt.__index = function( _, k ) return method( k ) end
	end
	getmetatable( object ).__index = mt.__index
	env.print = function( s, a, level )
		if type( s ) ~= "string" or string.sub( s, 1, 2 ) ~= "\1C" then return end
		s = string.sub( s, 3 )
		if s == "role" then return role end
		if s == "who" then return who end
		if string.sub( s, 1, 4 ) == "log\2" then table.insert( C.logs, string.sub( s, 5 ) ); return end
		if string.sub( s, 1, 3 ) == "ev\2" then table.insert( C.published, { call = string.sub( s, 4 ), who = a, level = level } ); return end
		if s == "p2" then return C.p2 and "1" or nil end
		if s == "p2build" then return C.building and "1" or nil end
		if s == "flag\2has_result" then return C.result and "1" or nil end
		if s == "poll" then return table.remove( C.events, 1 ) end
		if string.sub( s, 1, 5 ) == "exec\2" then table.insert( C.trace, "exec" ); return end
		-- the object scripts' runtime: one object, called "obj"
		if string.sub( s, 1, 4 ) == "sid\2" or string.sub( s, 1, 6 ) == "sinit\2" then return "obj" end
		if string.sub( s, 1, 8 ) == "sev\2obj\2" then table.insert( C.published, { call = string.sub( s, 9 ) } ); return end
		if s == "spoll\2obj" then return table.remove( C.events, 1 ) end
		if s == "hbeg" or s == "hend" or string.sub( s, 1, 5 ) == "flag\2" then return end
		M.fail( "unknown runtime command " .. s )
	end
	env.dofile = function( name )
		local p = string.gsub( string.gsub( name, "^game:\\common", M.common ), "\\", "/" )
		local f, err = loadfile( p )
		if f == nil then error( err ) end
		setfenv( f, env )
		f()
	end
	-- the port's function that loads the shared includes and the mission's constants
	env.LoadEventStdScriptFile = function()
		env.dofile( "game:\\common\\event\\include\\inc.lua" )
	end
	C.env, C.eo = env, eo
	local f, err = loadfile( path )
	if f == nil then error( err ) end
	setfenv( f, env )
	f()
	return C
end

function M.call( C, name, a1, a2, a3 )
	local f = C.env[ name ]
	C.trace = {}
	local ok, err = pcall( f, C.eo, a1, a2, a3 )
	return table.concat( C.trace, "\n" ), ok, err
end
return M
