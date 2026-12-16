set -e
d=$1
sha256sum build/reldebug/src/libduckdb.so dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_coalesce_compaction/probe.cpp > "$d/identity"
c++ -O1 -g0 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_coalesce_compaction/probe.cpp -L build/reldebug/src -lduckdb -o "$d/measure"
"$d/measure" >"$d/measure.tsv"
sha256sum --check "$d/identity"
