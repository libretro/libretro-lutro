local util = require("util")

local counter = 0
local player = { name = "hero", pos = { x = 1, y = 2 }, items = { "sword", "shield" } }

local function add(a, b)
   local sum = a + b
   return sum
end

function lutro.load()
   print("game loaded")
end

function lutro.update(dt)
   counter = counter + 1
   local doubled = add(counter, counter)
   player.pos.x = util.clamp(doubled, 0, 100)
   if counter == 8 then
      error("boom at " .. counter)
   end
end

function lutro.draw()
   require("worker").step()
   twice(1)
end

twice = loadstring("return function(x)\n   return x * 2\nend")()
