-- Сценарий A: только GET /health.
function request()
  return wrk.format("GET", "/health", {})
end
