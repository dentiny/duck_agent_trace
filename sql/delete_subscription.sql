DELETE FROM {{catalog}}.agent_trace_state.subscriptions
WHERE name = $1;
