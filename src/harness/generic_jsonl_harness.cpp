#include "harness/generic_jsonl_harness.hpp"

#include <utility>

namespace duckdb {

GenericJsonlHarness::GenericJsonlHarness(string name_p) : name(std::move(name_p)) {
}

string GenericJsonlHarness::Name() const {
	return name;
}

} // namespace duckdb
