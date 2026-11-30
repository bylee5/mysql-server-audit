-- connect-heavy workload: every event opens a new connection, runs one
-- query and disconnects. Produces CONNECT + QUERY + DISCONNECT records.
function thread_init()
  drv = sysbench.sql.driver()
end

function event()
  local con = drv:connect()
  con:query("SELECT 1")
  con:disconnect()
end
