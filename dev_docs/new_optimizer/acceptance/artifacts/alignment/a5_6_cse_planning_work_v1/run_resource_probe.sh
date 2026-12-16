#!/usr/bin/env bash
set -eu
d=$1
mkdir -- "$d"
sha256sum build/reldebug/src/libduckdb.so dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/resource_probe.cpp > "$d/identity"
c++ -O1 -g0 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/resource_probe.cpp -L build/reldebug/src -lduckdb -DMEASURE_ALLOCATIONS -o "$d/memory"
c++ -O1 -g0 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/resource_probe.cpp -L build/reldebug/src -lduckdb -DMEASURE_ALLOCATIONS -DMEASURE_SEARCH -o "$d/search"
c++ -O1 -g0 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/resource_probe.cpp -L build/reldebug/src -lduckdb -o "$d/time"
"$d/memory" >"$d/memory.tsv"
"$d/time" >"$d/time.tsv"
"$d/search" >"$d/search.tsv"
sha256sum --check "$d/identity"
