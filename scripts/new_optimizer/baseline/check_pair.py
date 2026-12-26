"""Exercise the compiled pair driver with deliberate result differences outside the benchmark."""

import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("driver", "yihudb", "extension", "scratch"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    flag = "current_setting('debug_enable_cbo')"
    rows = f"""SELECT k,v FROM (
        SELECT * FROM (VALUES (1,1),(1,2),(1,1),(1,NULL),(2,4)) t(k,v)
        ORDER BY IF({flag},v,-v)) u"""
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
        (f"SELECT IF({flag},-0.0::DOUBLE,0.0::DOUBLE) AS v", "check_values"),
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
        expected.extend(
            ("Q1", side, "equal" if i else "first") for i, side in enumerate("BABAAB")
        )
        for mode, batch, verdicts in (
            ("observe", lines, expected),
            ("observe-release", lines[: len(cases)], expected[: 2 * len(cases)]),
        ):
            run = subprocess.run(
                [
                    args.driver.resolve(),
                    root,
                    root / mode,
                    args.extension.resolve(),
                    mode,
                ],
                input="".join(batch),
                text=True,
                stdout=subprocess.PIPE,
                timeout=30,
            )
            records = [line.split("\t") for line in run.stdout.splitlines()]
            if (
                run.returncode != 2
                or [(r[0], r[1], r[-1]) for r in records] != verdicts
                or any(r[5] != {"A": "1", "B": "2"}[r[1]] for r in records)
            ):
                raise RuntimeError(run.stdout)


if __name__ == "__main__":
    main()
