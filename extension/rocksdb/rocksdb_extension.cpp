#include "duckdb/main/extension/extension_loader.hpp"

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(rocksdb, loader) {
	// S1 installs value contracts/dependencies only. SQL storage registration is S4.
	(void)loader;
}
}
