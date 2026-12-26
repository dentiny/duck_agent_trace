# agent_trace

DuckDB extension for continuous coding-agent trajectory collection, ATIF-v1.8 normalization, Lance ingestion, and session persistence.

## Building

```sh
git submodule update --init --recursive
make
```

The main build artifacts are:

```sh
./build/release/duckdb
./build/release/test/unittest
./build/release/extension/agent_trace/agent_trace.duckdb_extension
```

## Running the tests

```sh
make test
```

## Loading the extension

```sql
LOAD agent_trace;
```
