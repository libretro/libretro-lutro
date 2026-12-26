local worker = { ticks = 0 }

local co = coroutine.create(function()
   while true do
      worker.ticks = worker.ticks + 1
      coroutine.yield(worker.ticks)
   end
end)

function worker.step()
   local ok, n = coroutine.resume(co)
   return n
end

return worker
