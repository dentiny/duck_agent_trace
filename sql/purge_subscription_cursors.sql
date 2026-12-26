DELETE FROM {{catalog}}.agent_trace_state.session_cursors
WHERE subscription_name = $1;
