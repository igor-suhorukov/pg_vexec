# Automatic box joins for selective point distances

On PostgreSQL 19 and PostGIS 3.7.0 the two planner changes remove the need to rewrite the [original SQL](README.md) or adjust the session threshold in the measured cases. All comparisons below use identical SQL on both builds.

* `9a3ca86` recognizes the built-in inclusive float8 comparison with a constant on either side of the registered geometry distance function. The executor expands the probe box and evaluates the original comparison for each candidate. The pack must recognize the PostGIS version, extension membership, function signature, C symbol, library and point types. Older packs can continue to supply their existing predicates.
* `be33d8e` extends the same selective plan choice to point radius joins with 4,096 to 9,999 estimated rows on the larger input. This includes `ST_DWithin`. Other scans keep their usual threshold. Raising `vexec.min_rows` above 10,000 disables the exception.

Auto mode requires an unfiltered inner join without a row goal, at least 64 estimated build rows, matching 2-D point columns with the same positive SRID and usable statistics on the larger side. The radius must be nonnegative and below FLT_MAX. The planner builds on the smaller side and requires the search diameter to be less than half the longer estimated axis. These are conservative planning heuristics. Clustering and stale statistics can make them misjudge selectivity. Only the input values and original predicate determine matches.

## Measurements

Each cell shows median server execution times in milliseconds. CPU 4 isolates the relevant commit against its parent. CPU 7 reverses the starting order and measures both commits against `29d81b2`. Each comparison uses three warmups and 12 alternating measured pairs. The speedup column uses the median within-pair ratio on CPU 4.

| Query | CPU 4 before → after | Speedup | CPU 7 before → after |
|---|---:|---:|---:|
| Distance ≤ 5,000 | 185.610 → 2.276 | 81.84× | 197.427 → 2.362 |
| Distance ≤ 50,000 | 186.420 → 5.621 | 33.23× | 198.001 → 5.967 |
| Distance ≤ 300,000 | 193.528 → 67.186 | 2.88× | 204.947 → 71.224 |
| Distance ≤ 2,000,000 | 203.138 → 202.501 | 1.01× | 215.283 → 215.128 |
| Grid, distance ≤ 5,000 | 236.126 → 3.994 | 59.11× | 249.085 → 4.228 |
| Small, distance ≤ 5,000 | 62.396 → 0.832 | 74.78× | 66.784 → 0.873 |
| Small, DWithin 5,000 | 72.139 → 0.861 | 83.85× | 75.793 → 0.896 |
| Small, DWithin 50,000 | 72.389 → 2.161 | 33.43× | 76.157 → 2.218 |
| Small, DWithin 5,000 with GiST | 1.326 → 0.851 | 1.56× | 1.378 → 0.875 |
| Small, DWithin 2,000,000 | 80.147 → 81.001 | 0.99× | 84.480 → 84.916 |

The Thailand fixture has 12,710 projected OSM way centres and 128 anchors. At 5,000 projection units the tree checked 4,502 of 1,626,880 pairs and found 4,186 matches. The small case uses the first 4,096 centres and the same anchors. It checked 1,755 pairs and found 1,651 matches. All three near-total overlap controls kept the nested loop. Their paired changes across the two runs ranged from −1.02% to +0.83%. The grid uses 16,384 sites without any OSM data.

Each build's auto results matched native results in both directions of `EXCEPT ALL`. Tests included commuted arguments, ties, NULL, empty and nonfinite points, near-zero distances, duplicates, untyped geometry, mixed SRIDs and runtime parameters. At 64 KiB work memory both batch formats matched the native 80,240 pairs over four build blocks. All 51 pg_vexec tests, 12 metamorphic cases and 16 PostGIS pack tests passed.

## Release comparison against 29d81b2

Each row combines the initial series with an independent series that reversed the build order. Both excluded the warmup pair for each mode. Change is the median of the paired wall time changes. A positive number means slower. The two elapsed time columns are separate medians and can differ in direction from the paired change.

| Suite | Mode | Pairs | Before s | Both changes s | Paired change | Differences from upstream per build |
|---|---|---:|---:|---:|---:|---:|
| REL_19_STABLE | auto | 10 | 5.0876 | 5.0971 | +0.25% | 31 |
| PostgreSQL | force | 10 | 5.3536 | 5.2899 | −0.01% | 86 |
| PostgreSQL | off | 10 | 5.0866 | 5.1384 | +0.97% | 0 |
| PostGIS 3.7.0 | auto | 10 | 8.0261 | 8.0274 | −0.93% | 3 |
| PostGIS | force | 10 | 8.1099 | 8.0419 | −0.89% | 9 |
| PostGIS | off | 3 | 8.3880 | 8.2963 | −0.30% | 0 |

The 243 PostgreSQL and 137 PostGIS core output files were byte-identical between builds in all 65 paired runs including warmups. PostGIS ran two additional uninstall checks. Both builds differed from upstream in enabled modes. PostGIS matched off after normalizing the two vector scan names. PostgreSQL auto ranged from −3.05% to +2.74% per pair. Its paired median was +1.43% in the first four pairs and +0.15% in the six reversed pairs. PostGIS force moved from +1.96% to −0.89%. These measurements show no clear suite slowdown and cannot rule out a small regression.

Two 382-query general sweeps and two nine-query spatial sweeps returned identical results and plan node lists between builds. Of 26 general queries over 1.5% slower on both CPUs, only `series_mod8_n64` crossed that threshold in both 81-pair repeats. The 301-pair repeats measured 0% on each CPU. With the release suites idle, the 201-pair repeats measured +0.90% and −0.89%. The 1.5% screen selects queries for more measurement. It does not establish a performance guarantee.

## Squared-distance retest

The archive contains a separate experimental patch against `be33d8e`. For `ST_DWithin` at radius 300,000 the paired median time fell 74.53% in 21 pairs. The two queries flagged after 81-pair repeats against the planner build, `like_miss` and `series_add`, did not consistently slow down across the longer repeats. However the final idle comparison against `29d81b2` still showed `series_sub` at +1.67% and +3.23% on CPUs 4 and 7. Baseline against itself measured 0% on both, while the two planner changes alone measured −3.33% and −4.84%. The difference is only one to two microseconds. The cause is uncertain and the comparison of the trial directly against the planner build measured 0% on both. Given this residual risk and the [earlier result](README.md#why-the-c-prototype-stays-out), the executable changes exclude the shortcut.

## Reproduction

Run `python3 verify.py` to validate [the implementation archive](implementation.zip) and recompute the results. [The baseline instructions](reproduce.md) give the catalog references, exact source revisions, fixture, build dependencies and release drivers. Use independent builds of `29d81b2`, `9a3ca86` and `be33d8e` under prefixes p0, p1 and p2, with equivalent disposable servers s0, s1 and s2. Run the following commands from this directory.

```sh
python3 implementation.py /tmp/s0 /tmp/s1 --stage distance --plans distance.json > distance.csv
python3 implementation.py /tmp/s1 /tmp/s2 --stage small --plans small.json > small.csv
python3 implementation.py /tmp/s0 /tmp/s2 --cpu 7 --reverse --plans both.json > both.csv
for layout in postgres arrow; do
    psql -X -h /tmp/s2 -v distance=1 -c "SET vexec.batch_format=$layout" -f edges.sql
done
```

The archive's `scripts/` records the local build and test commands. They assume the checkout at `/src`, the generated fixture at `/study/setup.sql` and scripts mounted at `/study`. Use `release.sh 2` then `confirm.sh` for the paired release runs. The PostgreSQL schedule ran on CPUs 0–3, 8–9 and 12–15. PostGIS servers used CPU 10 with the driver on CPU 11. The PostGIS run covers core and uninstall, excluding optional modules, upgrades, interrupts, slow cases and loader/dumper tests. Other tests shared the host on separate CPUs. The final `alone/` measurements ran after the release runs finished.

For the optional experiment apply `scripts/retest.patch` to a disposable copy of `be33d8e`, build p3 and start s3. Run `prototype.py /tmp/s2 /tmp/s3 --cpu 5 --pairs 21 --plans trial.json` with Python. The archived controls use the [scan driver](../2026-12-14-plan-check/compare_scans.py). Run `controls.sh 0 2 controls` and `controls.sh 2 3 trial-controls`, then rerun the queries listed in each `general-slower.txt` for 81 pairs on CPUs 4 and 7, reversing CPU 4. Files in `focused/` and `alone/` are named by server numbers then CPU, so `03-7` compares s0 with s3 on CPU 7. The `00` and `22` controls use independent sessions on the same server.
