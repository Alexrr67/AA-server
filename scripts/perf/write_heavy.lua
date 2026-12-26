-- Сценарий C: 50% POST /items, 30% PUT/PATCH /items/1, 20% DELETE.
-- DELETE берёт id из очереди объектов, созданных этим wrk-потоком, поэтому
-- не гоняется за уже удалёнными объектами. id=1 зарезервирован для PUT/PATCH.
local alive = {}

function init(args)
  math.randomseed(os.time() + math.floor(os.clock() * 1000000))
  alive = {}
end

local function json_value()
  return '{"value":' .. math.random(0, 1000000) .. "}"
end

function request()
  local operation = math.random(100)
  if operation <= 50 then
    local body = '{"name":"load","value":' .. math.random(0, 1000000) .. "}"
    return wrk.format(
      "POST",
      "/items",
      { ["Content-Type"] = "application/json" },
      body
    )
  elseif operation <= 65 then
    local body = '{"name":"hot","value":' .. math.random(0, 1000000) .. "}"
    return wrk.format(
      "PUT",
      "/items/1",
      { ["Content-Type"] = "application/json" },
      body
    )
  elseif operation <= 80 then
    return wrk.format(
      "PATCH",
      "/items/1",
      { ["Content-Type"] = "application/json" },
      json_value()
    )
  end

  local id = table.remove(alive)
  if id ~= nil then
    return wrk.format("DELETE", "/items/" .. id, {})
  end
  -- Пока этот поток ещё не получил ни одного 201, не тратим запрос на 404.
  return wrk.format(
    "PATCH",
    "/items/1",
    { ["Content-Type"] = "application/json" },
    json_value()
  )
end

function response(status, headers, body)
  if status == 201 and body ~= nil then
    local id = body:match('"id"%s*:%s*(%d+)')
    if id ~= nil then
      alive[#alive + 1] = tonumber(id)
    end
  end
end
