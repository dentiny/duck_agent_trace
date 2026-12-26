DELETE FROM {{catalog}}.agent_trace_state.file_watermarks
WHERE subscription_name = $1;
