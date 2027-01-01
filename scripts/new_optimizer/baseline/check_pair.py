"""Check pair driver verdicts and optionally test exact floating join aggregates."""

import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def check_pairs(args, root, mode, batch, verdicts, expected_exit, name, budget=None, *, report=False):
    command = [args.driver.resolve(), root, root / name, args.extension.resolve(), mode]
    if budget is not None:
        command.append(str(budget))
    run = subprocess.run(
        command,
        input="".join(batch),
        text=True,
        stdout=subprocess.PIPE,
        timeout=30,
    )
    lines = run.stdout.splitlines()
    if report:
        # Retain passing batches too, including the native repeats from this run.
        print("\n".join(f"{name}\t{line}" for line in lines), flush=True)
    records = [line.split("\t") for line in lines]
    paths = {"A": "1", "B": "1" if mode == "aa" else "2"}
    if (
        run.returncode != expected_exit
        or [(r[0], r[1], r[-1]) for r in records] != verdicts
        or any(len(r) != 9 or r[5] != paths[r[1]] for r in records)
    ):
        raise RuntimeError(run.stdout or f"{name} failed with exit {run.returncode}")


# Mutating statements must run exactly once on each independent database.
def before_after(index, setup, checks, change):
    for statements, orders in [
        (setup, ("AB",)),
        (checks, ("AABB", "BBAA")),
        ([change], ("AB",)),
        (checks, ("AABB", "BBAA")),
    ]:
        for sql in statements:
            yield f"Q{index}", sql, orders
            index += 1


def float_joins(args, root, composite=False):
    def inputs(f, d, e, value="(i%37)*0.1::double"):
        return (
            f"select i%13 as a,i%11 as b, {value} as v from range({f}) t(i)",
            f"select i%13 as a,i%3 as g from range({d}) t(i)",
            f"select i%11 as b from range({e}) t(i)",
        )

    def query(sources, reverse=False, filtered=False, boundary=None, argument="v"):
        f, d, e = sources
        join = f"{f} f join {d} d using(a) join {e} e using(b)"
        if reverse:
            join = f"{e} e join {f} f using(b) join {d} d using(a)"
        where = " where g>=0" if filtered else ""
        having = f" having sum({argument})>{boundary}::double" if boundary else ""
        return f"select g,sum({argument}) as s,count(*) as n from {join}{where} group by g{having} order by g;"

    def ranges(*args):
        return [f"({sql})" for sql in inputs(*args)]

    sizes = [
        (31, 53, 71),
        (200, 31, 61),
        (500, 31, 11),
        (13, 200, 61),
        (97, 97, 97),
        (997, 150, 21),
    ]
    variants = [
        query(ranges(*size), reverse, filtered)
        for size in sizes
        for reverse in (False, True)
        for filtered in (False, True)
    ]
    extension = str(args.extension.resolve()).replace("'", "''")
    setup = [f"LOAD '{extension}'; SET threads=1; SET memory_limit='256MB'; SET max_execution_time=5000;"]
    parquet = []
    sources = inputs(*sizes[0])
    if composite:
        sources = (
            "select i%13 a, i%11 b, i%13 k, (i%37)*0.1::double v from range(31) t(i)",
            "select i%13 a, i%13 k, i%3 g from range(53) t(i)",
            sources[2],
        )
    else:
        # Removing one matching row exposes rounding differences hidden by the original multiplicities.
        sources += ("select i%11 as b from range(1,71) t(i)",)
    for i, sql in enumerate(sources):
        file = f"{'composite' if composite else 'input'}{i}.parquet"
        setup.append(f"COPY ({sql}) TO '{file}' (FORMAT PARQUET);")
        path = str(root / file).replace("'", "''")
        parquet.append(f"read_parquet('{path}')")
    subprocess.run(
        [
            args.float_joins.resolve(),
            "-init",
            os.devnull,
            "-no-agent",
            "-unsigned",
            "-bail",
        ],
        input="\n".join(setup),
        cwd=root,
        text=True,
        timeout=30,
        check=True,
    )
    repeat = ("AABB", "BBAA")
    if composite:
        f, d, e = parquet
        source = f"from {e} e join {f} f using(b) join {d} d"
        total = f"select g,sum(v),count(*) {source} using(k,a) group by g"
        for index, op in enumerate(("", ">", "<="), 97001):
            having = f" having sum(v){op}421.7999999999999::double" if op else ""
            yield f"Q{index}", total + having + " order by g;", repeat
        # Both inputs have k=a. Check membership without projecting the sum, including exact decimal controls.
        index = 97004
        for keys, boundary in (("a", "421.7999999999999"), ("k,a", "382.9")):
            groups = f"select g,count(*) {source} using({keys}) group by g"
            for arg, typ in (("v", "double"), ("v::decimal(5,1)", "decimal(20,13)")):
                for op in (">", "<="):
                    yield f"Q{index}", f"{groups} having sum({arg}){op}{boundary}::{typ} order by g;", repeat
                    index += 1
        return
    fewer_matches = [*parquet[:2], parquet[3]]
    parquet = parquet[:3]
    seed = ranges(*sizes[0])
    f, d, e = ranges(*sizes[1])
    cases = {f"Q{i}": sql for i, sql in enumerate(variants, 90001)}
    cases.update(
        {
            "Q91001": query(seed),
            "Q91002": query(seed, boundary=416.6),
            "Q91003": query(parquet),
            "Q91004": query(parquet, boundary=416.6),
            "Q91005": query(ranges(*sizes[0], "(i%37)*0.1::decimal(2,1)")),
            "Q91006": query(parquet, boundary=382.9),
            "Q91007": query(seed, boundary=382.9),
            "Q91008": query(fewer_matches),
            "Q91009": query(fewer_matches, boundary=418.5),
            # Check membership without a projected sum masking the loss of the 860-row group.
            "Q91010": (
                f"select g,count(*) as n from {e} e join {f} f using(b) join {d} d using(a) "
                "group by g having sum(v)>=1490.2999999999997::double order by g;"
            ),
            "Q93001": query(
                ranges(
                    *sizes[0],
                    "CASE i%4 WHEN 0 THEN 1e16 WHEN 1 THEN -1e16 ELSE 1.0 END",
                )
            ),
        }
    )
    # Keep the surviving rows fixed while refreshing the join key statistics.
    tables = ["t0", "t1", "t2"]
    setup = [f"CREATE TABLE {table} AS {sql};" for table, sql in zip(tables, inputs(*sizes[0]))]
    setup.extend(["INSERT INTO t2 SELECT i+1000 FROM range(100) t(i);", "DELETE FROM t2 WHERE b>=1000;"])
    checks = [
        query(tables),
        query(tables, boundary=382.9),
        query(tables, boundary=416.6),
        query(tables, argument="v::decimal(5,1)"),
        "SELECT b FROM t2 ORDER BY rowid;",
    ]
    for key, sql in cases.items():
        yield key, sql, repeat

    yield from before_after(94001, setup, checks, "ANALYZE t2;")

    # Six identical inputs exclude row permutation as the cause of a changed sum.
    setup = [
        "CREATE TABLE facts AS SELECT 0::BIGINT b, 0::BIGINT g, 0.1::DOUBLE v FROM range(2);",
        "CREATE TABLE copies AS SELECT 0::BIGINT b FROM range(3);",
        "INSERT INTO copies VALUES (1), (2);",
        "DELETE FROM copies WHERE b>0;",
    ]
    total = "SELECT g, sum(v), count(*) FROM facts JOIN copies USING (b) GROUP BY g"
    checks = [total + suffix + ";" for suffix in ("", " HAVING sum(v)>0.6::DOUBLE", " HAVING sum(v)<=0.6::DOUBLE")]
    yield from before_after(95001, setup, checks, "ANALYZE copies;")

    # Grow the build input by one row while keeping all 128 aggregate inputs unchanged.
    setup = [
        "CREATE TABLE keys7 AS SELECT i AS k FROM range(7) t(i);",
        "CREATE TABLE measures AS SELECT i, i%7 AS k, 0::INTEGER g, 0.1::DOUBLE v FROM range(2048) t(i);",
    ]
    total = "SELECT g, sum(0.1::DOUBLE) AS s, count(*) FROM keys7 JOIN measures USING (k) WHERE i<128 GROUP BY g"
    checks = [total + suffix + ";" for suffix in ("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE")]
    checks.extend(
        [total.replace("keys7 JOIN measures", "measures JOIN keys7") + ";", total.replace("0.1::DOUBLE", "v") + ";"]
    )
    yield from before_after(96001, setup, checks, "INSERT INTO measures VALUES (2048, 2048%7, 0, 0.1);")

    yield from conditional_float_joins()

    # DISTINCT states are updated separately from the ordinary SUM in the same hash table.
    yield "Q99001", "CREATE TABLE states AS SELECT i, i%2 j, 0::INTEGER g FROM range(128) t(i);", ("AB",)
    index = 99002
    for companion in (
        "count(DISTINCT j)",
        "count(DISTINCT j) FILTER (WHERE j=1)",
        "count(DISTINCT j), sum(DISTINCT i)",
        "count(DISTINCT j), count(*)",
        "count(j)",
    ):
        total = f"SELECT g, sum(0.1::DOUBLE) AS s, {companion} FROM states GROUP BY g"
        for suffix in ("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"):
            yield f"Q{index}", total + suffix + ";", repeat
            index += 1

    # A short batch for a different group can suppress clustering of the next 128 rows.
    yield "Q99501", (
        "CREATE TABLE batch_groups AS SELECT i, i%7 k, (i//2048)::INTEGER g, 0.1::DOUBLE v FROM range(2176) t(i);"
    ), ("AB",)
    for index, prefix in ((99502, 123), (99504, 128)):
        grouped = f"FROM keys7 JOIN batch_groups USING (k) WHERE i<{prefix} OR i>=2048 GROUP BY g"
        yield f"Q{index}", f"SELECT g, sum(0.1::DOUBLE), sum(v), count(*) {grouped} ORDER BY g;", repeat
        yield f"Q{index + 1}", (
            f"SELECT g, count(*) {grouped} HAVING sum(0.1::DOUBLE)>=12.8::DOUBLE ORDER BY g;"
        ), repeat

    # A unique filtering input can preserve every group's row order but change aggregate batch boundaries.
    fact, dimension, selector = ranges(2047, 31, 1)
    by_group = f"{dimension} d USING (a)"
    by_key = f"{selector} e USING (b)"
    for index, first, second in ((99506, by_key, by_group), (99508, by_group, by_key)):
        grouped = f"FROM {fact} f JOIN {first} JOIN {second} GROUP BY g"
        yield f"Q{index}", f"SELECT g, sum(0.1::DOUBLE), sum(v), count(*) {grouped} ORDER BY g;", repeat
        yield f"Q{index + 1}", (
            f"SELECT g, count(*) {grouped} HAVING sum(0.1::DOUBLE)>=15.8::DOUBLE ORDER BY g;"
        ), repeat

    # Each sum can match partial aggregation in three of the six direct input orders.
    # The two sets of orders are disjoint, so changing join orientation cannot satisfy both.
    # Both key expressions produce [0, 0]. A redundant filter on either input also preserves
    # every joined row, but can change partial aggregation and the order of the direct join.
    for index, key, left, right in (
        (99601, "i%1", "", ""),
        (99605, "i//2", "", ""),
        (99608, "i%1", " WHERE i>=0", ""),
        (99614, "i%1", "", " WHERE i>=0"),
    ):
        paired = (
            f"FROM (SELECT {key} a, i%1 g FROM range(2) t(i){left}) d "
            f"JOIN (SELECT i%1 a, (i+1)/10.0 v, (17*i+1)/10.0 w FROM range(2) t(i){right}) f USING (a) GROUP BY g"
        )
        yield f"Q{index}", f"SELECT g, count(*), sum(v), sum(w) {paired} ORDER BY g;", repeat
        if left or right:
            predicates = ("sum(v)>0.6::DOUBLE", "sum(w)>3.8::DOUBLE", "sum(v)<=0.6::DOUBLE", "sum(w)<=3.8::DOUBLE")
        else:
            predicates = ("sum(v)>0.6::DOUBLE AND sum(w)>3.8::DOUBLE", "sum(v)<=0.6::DOUBLE OR sum(w)<=3.8::DOUBLE")
        for offset, predicate in enumerate(predicates, 1):
            yield f"Q{index + offset}", f"SELECT g, count(*) {paired} HAVING {predicate} ORDER BY g;", repeat
        if index != 99605:
            yield f"Q{index + len(predicates) + 1}", (
                f"SELECT g, count(*), sum(v::DECIMAL(3,1)), sum(w::DECIMAL(3,1)) {paired} ORDER BY g;"
            ), repeat

    # Exported states keep CASE inputs. Folding the original FILTER and folding its conjunction can differ.
    yield "Q99701", (
        "CREATE TABLE filter_levels AS SELECT i,(i%2)::INTEGER j,0::INTEGER h,0::INTEGER g FROM range(128) t(i);"
    ), ("AB",)
    partial = "count(CASE WHEN j<2 THEN 1 END) FILTER (WHERE j=0)"
    shared = "count(CASE WHEN i>=0 THEN 1 END) FILTER (WHERE j>=0 AND j<2)"
    plain = "count(*) FILTER (WHERE j>=0 AND j<2)"
    conditional = "count(CASE WHEN j=1 THEN 1 END) FILTER (WHERE j>=0)"
    for index, key, states in (
        (99702, "j>=0", plain),
        (99706, "j>=0", "count(CASE WHEN j<2 THEN 1 END) FILTER (WHERE j>=0)"),
        (99710, "i>=0", f"{conditional},{partial}"),
        (99714, "i>=0", f"{partial},{shared}"),
        (99718, "i>=0", f"{shared},{partial}"),
        # Identical filtered counts after normalization can have different update orders before it.
        (99722, "j>=0", "count(CASE WHEN j<2 THEN j END) FILTER (WHERE j>=0)"),
        (99726, "j>=0", "count(j) FILTER (WHERE j>=0 AND j<2)"),
        (99730, "i>=0", "count(CASE WHEN j=1 THEN j END) FILTER (WHERE j>=0)"),
        (99734, "i>=0", "count(j) FILTER (WHERE j>=0 AND j=1)"),
        # Statistics can merge the first pair of counts. In the second pair only the CASE filters out rows.
        (99754, "j>=0", f"{shared},{plain}"),
        (99758, "j>=0", f"{plain},{shared}"),
        (99762, "j>=0", f"{conditional},{shared}"),
        (99766, "j>=0", f"{shared},{conditional}"),
        # A partial CASE can be the only companion after its original FILTER folds away.
        (99770, "j>=0", conditional),
    ):
        source = f"FROM filter_levels GROUP BY GROUPING SETS ((g,h,({key})),(g))"
        for offset, having in enumerate(("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE")):
            yield f"Q{index + offset}", (
                f"SELECT grouping(g,h) k,sum(0.1::DOUBLE) s,{states} {source}{having} ORDER BY k;"
            ), repeat
        yield f"Q{index + 3}", f"SELECT grouping(g,h) k,sum(0.125::DOUBLE),{states} {source} ORDER BY k;", repeat

    yield from outer_combine_boundaries()


def grouping_set_queries():
    repeat = ("AABB", "BBAA")
    # Repeated empty sets expose each copy of the total computed from three partial states.
    yield "Q99301", (
        "CREATE TABLE levels AS SELECT (i%3)::INTEGER h, 0.1::DOUBLE v, 0.125::DOUBLE x FROM range(128) t(i);"
    ), ("AB",)
    index = 99302
    for copies in (1, 7, 8):
        sets = ", ".join(["(h)"] + ["()"] * copies)
        total = f"SELECT h, sum(v) AS s, count(*) FROM levels GROUP BY GROUPING SETS ({sets})"
        for suffix in ("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"):
            yield f"Q{index}", total + suffix + " ORDER BY h;", repeat
            index += 1
        yield f"Q{index}", total.replace("sum(v)", "sum(x)") + " ORDER BY h;", repeat
        index += 1

    # Equal bags of repeated groups can feed different floating-point addition orders to a parent.
    yield "Q99314", "CREATE TABLE pairs AS SELECT (i%2)::INTEGER g, (i%3)::INTEGER h FROM range(6) t(i);", ("AB",)
    sets = ", ".join(["(g,h)"] + ["(h)"] * 8)
    grouped = (
        "SELECT g,h,grouping(g,h) k,sum(CASE h WHEN 0 THEN 1e-1 WHEN 1 THEN 2e-1 ELSE 3e-1 END) s "
        f"FROM pairs GROUP BY GROUPING SETS ({sets})"
    )
    yield "Q99315", grouped + " ORDER BY ALL;", repeat
    yield "Q99316", f"SELECT sum(s) FROM ({grouped}) t;", repeat
    yield "Q99317", f"SELECT sum(s) FILTER (WHERE k>0) FROM ({grouped}) t;", repeat
    yield "Q99318", f"SELECT sum(s)>=10.8 FROM ({grouped}) t;", repeat
    yield "Q99319", f"SELECT sum(s) FROM ({grouped}) t HAVING sum(s)>=10.8;", repeat

    # Even exact child counts can change the batch sizes seen by a constant SUM.
    index = 99320
    for copies in (7, 8):
        sets = ", ".join(["(h)"] + ["()"] * copies)
        counts = f"SELECT grouping(h) k, count(*) c FROM levels GROUP BY GROUPING SETS ({sets})"
        total = f"SELECT sum(0.1::DOUBLE) s, count(*), sum(c) FROM ({counts}) t WHERE k=1"
        for suffix in ("", " HAVING s>=0.8::DOUBLE", " HAVING s<0.8::DOUBLE"):
            yield f"Q{index}", total + suffix + ";", repeat
            index += 1
        yield f"Q{index}", total.replace("0.1::DOUBLE", "0.125::DOUBLE") + ";", repeat
        index += 1

    # Disabling buffering can change the sum when one grouping set spans several input batches.
    for index, groups, predicate, boundary in (
        (99328, 2049, "k>0", "409.8"),
        (99332, 4097, "k>0 AND coalesce(h,0)%127=0", "6.6"),
    ):
        yield f"Q{index}", (
            f"CREATE OR REPLACE TABLE batches AS SELECT (i%{groups})::INTEGER h,(i%7)::INTEGER g "
            f"FROM range({2 * groups}) t(i);"
        ), ("AB",)
        total = (
            "SELECT sum(0.1::DOUBLE) s, sum(0.125::DOUBLE), sum(c), count(*) FROM "
            "(SELECT g,h,grouping(g,h) k,count(*) c FROM batches GROUP BY GROUPING SETS ((g,h),(h),(h))) u "
            f"WHERE {predicate}"
        )
        for offset, op in enumerate(("", ">", "<="), 1):
            having = f" HAVING s{op}{boundary}::DOUBLE" if op else ""
            yield f"Q{index + offset}", total + having + ";", repeat

    # A constant argument can round above the boundary when the grand total combines partial states.
    total = "SELECT sum(0.1::DOUBLE) s FROM levels GROUP BY GROUPING SETS ((h), ()) HAVING grouping(h)=1"
    for index, suffix in enumerate(("", " AND s>12.8::DOUBLE", " AND s<=12.8::DOUBLE"), 99336):
        yield f"Q{index}", total + suffix + ";", repeat
    yield "Q99339", total.replace("0.1::DOUBLE", "0.125::DOUBLE") + ";", repeat

    # Only the (h) branch can drop ORDER BY h. This changes whether the other SUM can cluster.
    yield "Q99340", (
        "CREATE TABLE ordered_levels AS SELECT (i//128)::INTEGER h, i, 0.125::DOUBLE v FROM range(256) t(i);"
    ), ("AB",)
    total = "SELECT h, sum(0.1::DOUBLE) s, sum(v ORDER BY h) FROM ordered_levels GROUP BY GROUPING SETS ((h), ())"
    for index, suffix in enumerate(("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"), 99341):
        yield f"Q{index}", total + suffix + " ORDER BY h;", repeat
    yield "Q99344", total.replace("ORDER BY h", "ORDER BY h, i") + " ORDER BY h;", repeat
    yield "Q99345", total.replace(" ORDER BY h", "") + " ORDER BY h;", repeat

    # Equal values with different bindings let only the h branch discard the ordering.
    yield "Q99346", "CREATE TABLE sibling_keys AS SELECT *, h AS j FROM ordered_levels;", ("AB",)
    index = 99347
    for states, sets in (
        ("sum(0.1::DOUBLE) s, sum(v ORDER BY h), count(DISTINCT i)", "(h),(j)"),
        ("sum(0.1::DOUBLE ORDER BY h) s, count(DISTINCT i)", "(h),(j)"),
        ("sum(0.1::DOUBLE) s, sum(v ORDER BY h), sum(CASE WHEN i%2=0 THEN 1 ELSE 0 END)", "(h),(j),()"),
    ):
        total = f"SELECT grouping(h,j), coalesce(h,j), {states} FROM sibling_keys GROUP BY GROUPING SETS ({sets})"
        for suffix in ("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"):
            yield f"Q{index}", total + suffix + " ORDER BY ALL;", repeat
            index += 1

    # Simplification can leave equal keys in different slots. Statistics can also change a computed key.
    for index, key, order in ((99356, "h+0", "h"), (99359, "h+2", "h+2")):
        total = (
            f"SELECT grouping(h,{key}), h, {key}, sum(0.1::DOUBLE) s, sum(v ORDER BY {order}) "
            f"FROM ordered_levels GROUP BY GROUPING SETS ((h),({key}))"
        )
        for offset, suffix in enumerate(("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE")):
            yield f"Q{index + offset}", total + suffix + " ORDER BY ALL;", repeat

    # Equal floating minima can have different signs after combining finer aggregate states.
    yield "Q99362", (
        "CREATE TABLE signed_levels AS SELECT ((i+1)%3)::INTEGER h, (i%5)::INTEGER j, "
        "CASE WHEN i%2=0 THEN '-0'::DOUBLE ELSE 0::DOUBLE END v FROM range(128) t(i);"
    ), ("AB",)
    for index, copies in ((99363, 2), (99366, 7)):
        sets = ", ".join(["(h,j)", "(h)"] + ["()"] * copies)
        source = (
            f"FROM (SELECT grouping(h) k, h, min(v) c FROM signed_levels GROUP BY GROUPING SETS ({sets})) s WHERE k=1"
        )
        yield f"Q{index}", f"SELECT c {source};", repeat
        for offset, predicate in enumerate(("signbit(c)", "NOT signbit(c)"), 1):
            yield f"Q{index + offset}", f"SELECT count(*) {source} GROUP BY c HAVING {predicate};", repeat

    # Distinct levels can change which tied zero reaches the grand total last.
    yield "Q99369", (
        "CREATE TABLE signed_keys AS SELECT * FROM (VALUES (1,2,3,4,'-0'::DOUBLE), "
        "(0,3,1,2,0::DOUBLE)) t(h,j,a,b,v);"
    ), ("AB",)
    levels = ("(h,j,a,b)", "(h,j,a)", "(h,j)", "(h)", "(h,a)", "(a)", "(j)", "(b)")
    for index, size in ((99370, 7), (99372, 8), (99374, 9)):
        sets = ", ".join(levels[: size - 1] + ("()",))
        source = (
            "FROM (SELECT grouping(h,j,a,b) k, h, max(v) c FROM signed_keys "
            f"GROUP BY GROUPING SETS ({sets})) s WHERE k=15"
        )
        yield f"Q{index}", f"SELECT c {source};", repeat
        yield f"Q{index + 1}", f"SELECT h {source} AND signbit(c);", repeat


def shared_order_inputs():
    repeat = ("AABB", "BBAA")
    # Sharing the whole grouping key and sharing just its ordering operand can yield different update orders.
    yield "Q99738", (
        "CREATE TABLE order_slots AS SELECT i,(i%2)::INTEGER j,0::INTEGER g,0.125::DOUBLE v FROM range(128) t(i);"
    ), ("AB",)
    for index, key, companion in (
        (99739, "j>=0 AND j<2", "sum(v ORDER BY j>=0)"),
        (99742, "(j>=0 AND j<2) AND i>=0", "sum(v ORDER BY j>=0)"),
        (99745, "j>=0 AND i%2=0", "sum(v ORDER BY j>=0)"),
        (99748, "j>=0 AND j<2", "list(i ORDER BY j>=0)"),
        (99751, "j>=0 AND j<2", "list(i ORDER BY j>=0,i DESC)"),
    ):
        for offset, having in enumerate(("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE")):
            yield f"Q{index + offset}", (
                f"SELECT g,({key}) k,sum(0.1::DOUBLE) s,count(*) FILTER (WHERE j>=0 AND j<2),{companion} "
                f"FROM order_slots GROUP BY g,({key}){having} ORDER BY g,k;"
            ), repeat


def outer_combine_boundaries():
    # Both orientations deliver 1e16, 1, 1 in that order. A separate unmatched pipeline can combine the ones first.
    setup = [
        "CREATE OR REPLACE TABLE m AS SELECT i, 0::INTEGER g, "
        "CASE i WHEN 0 THEN 10000000000000000 ELSE 1 END::BIGINT v FROM range(3) t(i);",
        "CREATE OR REPLACE TABLE d AS SELECT IF(i=0,i,NULL) u FROM range(4) t(i);",
    ]
    source = " FROM m LEFT JOIN d ON m.i=d.u GROUP BY g"
    total = "SELECT sum(v::DOUBLE)-1e16 s" + source
    checks = [total + suffix + ";" for suffix in ("", " HAVING s>0", " HAVING s<=0")]
    checks.append("SELECT sum(v)" + source + ";")
    yield from before_after(99801, setup, checks, "INSERT INTO d VALUES (NULL);")


def conditional_float_joins():
    repeat = ("AABB", "BBAA")
    # The SUM input can become a constant vector through projection or at execution time.
    yield "Q98001", "CREATE TABLE amounts AS SELECT i, 0::INTEGER g FROM range(128) t(i);", ("AB",)
    yield "Q98002", "CREATE TABLE flags AS SELECT i, i%2 j FROM range(128) t(i);", ("AB",)
    index = 98003
    counts = ("count(CASE WHEN j=1 THEN 1 END)", "count(*) FILTER (WHERE j=1)")
    # Statistics can eliminate a true filter. A scaled count also needs a final projection.
    controls = (
        "count(CASE WHEN j>=0 THEN 1 END)",
        "count(CASE WHEN j IS NOT NULL THEN 1 END)",
        "sum(CASE WHEN j=1 THEN 1 ELSE 0 END)",
    )
    for source, argument, companions in (
        ("(SELECT i, g, 0.1::DOUBLE x FROM amounts) t", "x", counts),
        ("amounts", "CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END", counts + controls),
    ):
        for count in companions:
            total = f"SELECT g, sum({argument}) AS s, {count} FROM {source} JOIN flags USING (i) GROUP BY g"
            for suffix in ("", " HAVING s>=12.8::DOUBLE", " HAVING s<12.8::DOUBLE"):
                yield f"Q{index}", total + suffix + ";", repeat
                index += 1

    # A nullable SUM argument may require an additional unfiltered count even when the join excludes NULLs.
    yield "Q98024", "CREATE TABLE grouped_measures AS SELECT i, 0::INTEGER g FROM range(256) t(i);", ("AB",)
    yield "Q98025", (
        "CREATE TABLE labels AS SELECT i, i%2 j, CASE WHEN i%3<>0 THEN i%2 END z, "
        "CASE WHEN i%2=0 THEN i END u FROM range(512) t(i);"
    ), ("AB",)
    for number, (key, companion) in enumerate(
        (
            ("i", "sum(CASE WHEN j=1 THEN j ELSE 0 END)"),
            ("i", "sum(CASE WHEN j=1 THEN z ELSE 0 END)"),
            ("u", "sum(CASE WHEN j=1 THEN u ELSE 0 END)"),
            ("u", "sum(CASE WHEN m.i%3=1 THEN u ELSE 0 END)"),
            ("i", "count(CASE WHEN j>=0 THEN 1 END) FILTER (WHERE j>=0)"),
            ("i", "count(CASE WHEN j>=0 AND j<2 THEN 1 END) FILTER (WHERE j>=0)"),
        ),
        98026,
    ):
        yield f"Q{number}", (
            f"SELECT g, sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END), {companion} "
            f"FROM grouped_measures m JOIN labels d ON m.i=d.{key} GROUP BY g;"
        ), repeat

    # Share a whole filter or one of its operands with another aggregate before statistics propagation.
    amount = "sum(CASE WHEN g=0 THEN 0.1::DOUBLE ELSE 1 END)"
    shared = ", min(j>=0) FILTER (WHERE j=1)"
    for number, (predicate, extra, having) in enumerate(
        (
            ("j>=0", shared, ""),
            ("j>=0 AND j<2", "", ""),
            ("j>=0 AND j<2", shared, ""),
            ("j>=0 AND j<2", shared, f" HAVING {amount}>25.6::DOUBLE"),
        ),
        98032,
    ):
        yield f"Q{number}", (
            f"SELECT g, {amount}, count(*) FILTER (WHERE {predicate}){extra} "
            f"FROM grouped_measures m JOIN labels d ON m.i=d.i GROUP BY g{having};"
        ), repeat


def unmatched_float_joins():
    yield "Q99101", "CREATE TABLE l AS SELECT i, (i*79)%3000 k, i%7 j, (i%37)*0.1::DOUBLE v FROM range(3000)t(i);", (
        "AB",
    )
    yield "Q99102", "CREATE TABLE r AS SELECT i%3000 k, i%9 j FROM range(301)t(i);", ("AB",)
    total = "SELECT count(r.k), sum(l.v), count(*) FROM l LEFT JOIN r ON l.k<r.k WHERE r.k IS NULL"
    for index, suffix in enumerate(("", " HAVING sum(l.v)>=4870.2::DOUBLE", " HAVING sum(l.v)<4870.2::DOUBLE"), 99103):
        yield f"Q{index}", total + suffix + ";", ("AABB", "BBAA")


def split_outer_float_joins():
    # A right hash join can emit the 128 unmatched rows in a separate pipeline.
    left = "CREATE OR REPLACE TABLE m AS SELECT i, 0::INTEGER g FROM range(256) t(i);"
    yield "Q99201", left, ("AB",)
    yield "Q99202", "CREATE TABLE d AS SELECT i, CASE WHEN i%2=0 THEN i END u FROM range(512) t(i);", ("AB",)
    total = (
        "SELECT g, sum(0.1::DOUBLE) s, "
        "count(*) FILTER (WHERE d.i IS NULL) "
        "FROM m LEFT JOIN d ON m.i=d.u GROUP BY g"
    )
    checks = [total + suffix + ";" for suffix in ("", " HAVING s>25.6::DOUBLE", " HAVING s<=25.6::DOUBLE")]
    checks.append(total.replace("0.1::DOUBLE", "0.1::DECIMAL(3,1)") + ";")
    for index, sql in enumerate(checks, 99203):
        yield f"Q{index}", sql, ("AABB", "BBAA")

    # One extra NULL key changes the native join orientation without changing any match.
    right = "CREATE OR REPLACE TABLE d AS SELECT i, CASE WHEN i<128 THEN 2*i END u FROM range(237) t(i);"
    yield from before_after(99401, [left, right], checks, "INSERT INTO d VALUES (237,NULL);")
    yield from outer_combine_boundaries()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("driver", "yihudb", "extension", "scratch"):
        parser.add_argument(name, type=Path)
    parser.add_argument(
        "--float-joins",
        type=Path,
        metavar="DUCKDB",
        help="verify exact floating joins across CBO budgets and emit batch-prefixed A/A and A/B driver rows as TSV",
    )
    args = parser.parse_args()
    flag = "current_setting('debug_enable_cbo')"
    rows = f"""SELECT k,v FROM (
        SELECT * FROM (VALUES (1,1),(1,2),(1,1),(1,NULL),(2,4)) t(k,v)
        ORDER BY IF({flag},v,-v)) u"""
    zero = f"IF({flag},-0.0::DOUBLE,0.0::DOUBLE)"
    cases = [
        (rows, "equal"),
        (rows + " ORDER BY k DESC NULLS FIRST", "equal"),
        (
            f"SELECT i%2 AS k, IF({flag},i%2,1-i%2) AS v FROM range(4) t(i) ORDER BY k",
            "check_values",
        ),
        (
            f"SELECT (9007199254740992::HUGEINT + {flag}::INT)::DECIMAL(38,0) AS v",
            "check_values",
        ),
        (f"SELECT {zero} AS v", "check_values"),
        (f"SELECT [NULL,struct_pack(x := [{zero}]::FLOAT[1])] AS v", "check_values"),
        (f"SELECT map([1],[{zero}]) AS v", "check_values"),
        (f"SELECT [{zero}] AS v UNION ALL SELECT [-0.0::DOUBLE]", "check_values"),
        (f"SELECT [{zero}] AS v UNION ALL SELECT [-({zero})]", "equal"),
        (f"SELECT [{zero}] AS v UNION ALL SELECT [-({zero})] ORDER BY v", "equal"),
        (f"SELECT [{zero}] AS v ORDER BY v", "check_values"),
        (f"SELECT {flag} AS v LIMIT 1", "check_boundary"),
        (f"SELECT IF({flag},i>0,i>1) AS v FROM range(3) t(i)", "check_values"),
        (f"SELECT 1 AS k, {flag} AS v ORDER BY 1", "check_key"),
    ]
    with TemporaryDirectory(dir=args.scratch) as tmp:
        root = Path(tmp).resolve()
        (root / "data").symlink_to(args.yihudb.resolve() / "data")
        queries = root / "test/queries_full"
        queries.mkdir(parents=True)
        lines, expected = [], []
        for index, (sql, verdict) in enumerate(cases, 1):
            key = f"Q{index}"
            (queries / f"{key}.sql").write_text(sql)
            order = "AB" if index % 2 else "BA"
            lines.append(f"{key} {order}\n")
            expected.extend([(key, order[0], "first"), (key, order[1], verdict)])
        lines.extend(["Q3 ABABBA\n", "Q1 BABAAB\n"])
        expected.extend([("Q3", "A", "first"), ("Q3", "B", "check_values")])
        expected.extend(("Q1", side, "equal" if i else "first") for i, side in enumerate("BABAAB"))
        for mode, batch, verdicts in (
            ("observe", lines, expected),
            ("observe-release", lines[: len(cases)], expected[: 2 * len(cases)]),
        ):
            check_pairs(args, root, mode, batch, verdicts, 2, mode)

        if args.float_joins:
            failures = []
            for queries_to_check, modes in (
                (float_joins(args, root), (("observe", None), ("observe-seed", None))),
                (grouping_set_queries(), (("observe", None), ("observe-seed", None))),
                (shared_order_inputs(), (("observe", None), ("observe-seed", None))),
                (float_joins(args, root, composite=True), (("observe", 37500),)),
                (unmatched_float_joins(), (("observe", 512),)),
                (split_outer_float_joins(), (("observe", 4096),)),
                # Input normalization can reserve a pass but leave the deferred rewrite unfinished.
                (conditional_float_joins(), (("observe", 8),)),
            ):
                batch, verdicts = [], []
                for key, sql, orders in queries_to_check:
                    (queries / f"{key}.sql").write_text(sql)
                    # Repeat each reference side even when the first difference ends the sequence.
                    for order in orders:
                        batch.append(f"{key} {order}\n")
                        verdicts.extend((key, side, "equal" if j else "first") for j, side in enumerate(order))
                # Verify native repeatability on independent databases once per input, across all budgets.
                for mode, budget in (("aa", None), *modes):
                    name = f"float-joins-{batch[0].split()[0]}-{mode}" + (f"-{budget}" if budget is not None else "")
                    try:
                        check_pairs(args, root, mode, batch, verdicts, 0, name, budget, report=True)
                    except RuntimeError as error:
                        failures.append(f"{name}\n{error}")
            if failures:
                raise RuntimeError("\n".join(failures))


if __name__ == "__main__":
    main()
