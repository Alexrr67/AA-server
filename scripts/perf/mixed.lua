-- Сценарий E: равномерная смесь всех восьми ручек API.
-- Для DELETE используется очередь объектов, созданных этим wrk-потоком.
local alive = {}

function init(args)
  math.randomseed(os.time() + math.floor(os.clock() * 1000000))
  alive = {}
end

local function json_value()
  return '{"value":' .. math.random(0, 1000000) .. "}"
end

local function json_item()
  return '{"name":"mixed","value":' .. math.random(0, 1000000) .. "}"
end

function request()
  local operation = math.random(8)
  if operation == 1 then
    return wrk.format("GET", "/health", {})
  elseif operation == 2 then
    return wrk.format("GET", "/items?offset=0&limit=20", {})
  elseif operation == 3 then
    return wrk.format("GET", "/items/1", {})
  elseif operation == 4 then
    return wrk.format(
      "POST",
      "/items",
      { ["Content-Type"] = "application/json" },
      json_item()
    )
  elseif operation == 5 then
    return wrk.format(
      "PUT",
      "/items/1",
      { ["Content-Type"] = "application/json" },
      json_item()
    )
  elseif operation == 6 then
    return wrk.format(
      "PATCH",
      "/items/1",
      { ["Content-Type"] = "application/json" },
      json_value()
    )
  elseif operation == 7 then
    local id = table.remove(alive)
    if id ~= nil then
      return wrk.format("DELETE", "/items/" .. id, {})
    end
    return wrk.format("GET", "/health", {})
  end
  return wrk.format(
    "POST",
    "/items/1/increment",
    { ["Content-Type"] = "application/json" },
    '{"delta":1}'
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
