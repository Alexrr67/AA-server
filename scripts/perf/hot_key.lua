-- Сценарий D: 100% POST /items/1/increment, delta=1.
-- Перед запуском должен существовать объект id=1.
function request()
  return wrk.format(
    "POST",
    "/items/1/increment",
    { ["Content-Type"] = "application/json" },
    '{"delta":1}'
  )
end
