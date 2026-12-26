-- Сценарий B: 90% GET /items/{id}, 10% PATCH /items/{id}.
-- Перед запуском должны существовать объекты id = 1..100.
function init(args)
  math.randomseed(os.time() + math.floor(os.clock() * 1000000))
end

function request()
  local id = math.random(1, 100)
  if math.random(100) <= 10 then
    local body = '{"value":' .. math.random(0, 1000000) .. "}"
    return wrk.format(
      "PATCH",
      "/items/" .. id,
      { ["Content-Type"] = "application/json" },
      body
    )
  end
  return wrk.format("GET", "/items/" .. id, {})
end
