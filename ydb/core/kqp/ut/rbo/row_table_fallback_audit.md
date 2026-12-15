# Disabling row-table fallback in KQP

**December 15, 2026 at 18:14 MSK** · Branch `rbo/row-table-fallback-audit` at `947b4e21a98` · Local main `72e4ed4ff7e`

**Keep row-table fallback on for now.** With it off, a named scalar query returns the wrong key and two ordered pages select the wrong rows. HybridRank can compile and then fail at execution. General YQL retry cannot catch these outcomes. Budget **27–51 engineer-days** for a rollout that keeps targeted YQL retries, or **57–104 engineer-days** for native coverage of the observed read workload. No production default was changed.

## Test results

The initial run covered **73 of 73 targets** and **16,197 named cases**. Of these, 15,932 passed, 260 failed, 4 aborted in the test harness and 1 timed out. The [case inventory](row_table_fallback_cases.tsv) records the first failure, default control and repeat for each affected case. **261 cases** failed twice with row fallback disabled and passed a default control on the same binary. 20 cases omitted from the initial output passed separately in both modes.

The 261 reproduced variants match the December 9 audit exactly. They fall into **24 problems** across eight areas. Three of the 261 ended in SIGABRT when test worker assertions fired, two on HybridRank execution and one on JSON index readiness. The other 258 were ordinary test failures. Both previously fixed streaming aggregation variants passed again.

The binaries list **16,217 distinct tests**. Listing timeouts omitted 10 from `tli`, eight from `federated_query/generic_ut` and two from `data_integrity`. Separate runs account for all 20. The Ya total of 16,234 also includes 30 successful and seven skipped style checks, and excludes the 20 omitted tests.

Four initial failures are excluded from the estimate and problem counts.

| Test | Reason for exclusion |
| --- | --- |
| `KqpOlapColumnDefaults::SparsedDefaultChangeViaPlainKeepsValues` | Expected 5 and got 9 under both settings on a column table. |
| `StreamingHistoryReplay::SharedStatelessReaderContinuesWithoutForce` | The default Ya control and the initial run both failed with socket read error 11. The Ya repeat with row fallback disabled passed. |
| `KqpJsonIndexes::SelectJsonExists_Literals+IsJsonDocument-IsStrict` | Port already in use during setup. Passed both settings twice in isolation. |
| `KqpOlapTiering::DeletedTierLookup` | Exceeded the shared 600-second chunk budget. Passed in isolation in 384 seconds with defaults and 365 seconds with row fallback disabled. |

### Failures by area

| Failure area | Cases | Evidence and next check |
| --- | ---: | --- |
| Results and execution | 8 | Three wrong-result cases, wildcard visibility, count metadata, mixed projection and zero-limit execution. Check result sets and schemas before plan details. |
| Client and transaction contracts | 4 | Two error statuses, a snapshot request and warning delivery. Check client behavior and consistency. |
| Hybrid search | 65 | A missing rewrite affects rank execution, validation, plans and two snapshot test variants. |
| JSON index selection | 61 | Check automatic JSON reads, diagnostics, multiple candidates and schema transitions. |
| Vector search | 16 | Check VectorTopK on actual shard requests, then HNSW counters and settings cache. |
| Read and lookup efficiency | 34 | Separate measured reads and bytes from missing lookup, limit, order and filter operators. |
| Optimizer settings and implementation | 17 | Compare window and hash join switches, column pruning and constant folding. |
| Plans and test expectations | 56 | Review EXPLAIN, metrics, reverse-read fields, eliminated joins and unordered comparisons. Some still require performance checks. |
| **Total** | **261** | Each test variant appears once. |

## Effort estimate

The switch itself is a configuration edit. The estimate is for enabling it without knowingly shipping the failure modes below. One engineer-day means a day of engineering effort including focused tests and review fixes. The ranges assume familiarity with KQP and access to the existing test fixtures and two candidate patches. They exclude calendar time for review queues, continuous integration and a production soak.

| Work including tests | Guarded rollout, engineer-days | Native support, engineer-days |
| --- | ---: | ---: |
| Ordered subqueries, empty limits, hidden columns and scalar schema | 4–8 | 4–8 |
| Transaction snapshot, warnings, error codes, mixed outputs | 3–6 | 3–6 |
| Hybrid search and JSON index selection, lifecycle and diagnostics | 4–7 | 18–32 |
| Vector Top-K, HNSW and index settings cache | 2–4 | 7–12 |
| Read amplification, secondary indexes, lookup joins and limits | 5–10 | 12–22 |
| Window and join settings, expression folding, mixed pushdown | 2–4 | 6–12 |
| EXPLAIN, metrics, order-insensitive and topology tests | 4–7 | 4–7 |
| Full suite, workload replay, telemetry and rollout checks | 3–5 | 3–5 |
| **Total** | **27–51** | **57–104** |

The two columns are alternative scopes. A guarded rollout keeps general retry and DML policy, and routes narrowly identified unsupported query shapes to YQL at compile time. It still requires fixing wrong results or proving that the guard catches the whole unsafe class. Native support implements the missing rules for the observed read workload. It leaves out removing the legacy compiler or porting all DML. The high-uncertainty items are specialized indexes, how narrowly a safe guard can be drawn, and whether measured read differences require new cost-model work. If a safe guard is unavailable, budget that row at native cost or keep the row fallback enabled.

### Suggested order of work

1. Start with `34be9a18ef8` for named ORDER BY and `8aff511890c` for LIMIT 0. Check each patch with its regression cases, then run them together. Fix wildcard visibility and verify scalar and mixed-storage schemas in the same milestone.
2. Prioritize HybridRank and JSON selection. Together these account for 126 cases, nearly half the total. Validate the compile-time guard against the full index lifecycle, warnings and negative tests before expanding eligibility. Address vector search and client contracts in parallel where staffing permits.
3. Investigate the 16 cases that measure physical work first within the 34 read and lookup cases. Change plan checks only once result, I/O and API requirements are clear. Keep the two unordered comparisons separate from the three wrong ordered results.
4. Re-run the complete suite against the proposed default, including fixtures outside TKikimrRunner. Replay a representative workload before a staged rollout.

## What the setting changes

At this revision the [table service defaults](../../../protos/table_service_config.proto#L655) are `EnableNewRBO=true`, `NewRBORolloutRatio=1.0`, `EnableFallbackOnRowTables=true`, `EnableFallbackOnDML=true`, `EnableFallbackOnMultipleStatements=false`, and `EnableFallbackToYqlOptimizer=true`. The new YQL parser has a separate switch, off by default. [Optimizer selection](../../compile_service/kqp_compile_actor.cpp#L48) happens per compilation and excludes internal ANALYZE. For ordinary SQL the new RBO forces YqlSelect translation.

The row flag rejects [ordinary reads](../../opt/rbo/kqp_rewrite_select.cpp#L2104), [explicit index reads](../../opt/rbo/kqp_rewrite_select.cpp#L592), and [predicate-write reads](../../opt/rbo/kqp_rewrite_select.cpp#L1779). The [native parser](../../host/kqp_host.cpp#L2784) also checks it when loading DataShard metadata. Rejecting one read can send the entire compilation, including a mixed row/column query, back to YQL. Turning the flag off allows those plans to continue. DML policy remains independent.

The [compile actor](../../compile_service/kqp_compile_actor.cpp#L123) ORs all four fallback flags. If any is enabled, a [failed new-RBO compilation](../../compile_service/kqp_compile_actor.cpp#L636) can retry with YQL. There is no such recovery for wrong results, missing index selection or execution errors after successful compilation. Configurations that relied solely on the row flag for implicit retry lose that protection. Audit overrides separately. The query replay tools also combine these flags.

To change the default, set [protobuf field 157](../../../protos/table_service_config.proto#L662) to `default = false` and retain its compile-cache invalidation option. An explicit `true` remains the rollback setting. The [test hook](../common/kqp_ut_common.cpp#L226) substitutes false only for an unset field on TKikimrRunner when the audit environment variable equals `row`. Explicit settings, other harnesses and direct compiler tests may never change paths. These counts describe the KQP test suite, including parameterizations and pure column tests. They do not measure production traffic or unique optimizer bugs.

## What changed in the failing requests

| Check | Expected with fallback | Observed without row fallback |
| --- | --- | --- |
| Named scalar ordered by key descending | Key 2 | Key 1 even though execution succeeded |
| Ordered page over primary key | Second page ends in 601 | Second page ends in 701 |
| Ordered page over Data and Key | Final page contains 301 | Final page contains 601 |
| Digest wildcard projection | 2 columns | 3 columns |
| Full-text wildcard projection | No internal ID | Exposes `__ydb_row_id` |
| Primary-key JSON predicate with LIMIT 0 | Empty result | PRECONDITION_FAILED from WideFetch |
| SecondaryNullDelete | Two optional counts of 2 | Two nonoptional counts of 2 |
| Mixed scan with explicit columns and `t.*` | `Key, Value1, Value2` first | `resource_id, timestamp` first, values match by column |
| Hybrid search candidate limits | Successful query | PRECONDITION_FAILED during execution |
| DependentSelect on Join1 | 1 row read | 9 rows read |
| TableSource using AS_TABLE | 3 base rows read | 6 rows read for the same three results |
| SecondaryIndexUsingInJoin2 | 2 base rows read | 5 rows read |
| IndexTopSortPushDown | 2 base rows read | 5 rows read |
| IndexLookup | 8 base-table bytes | 12 bytes for one row |
| AAARangeFullScan | 1 row read | 3 rows read |
| Memory allocation failure | OVERLOADED | PRECONDITION_FAILED |

Both fallback-disabled pages use an explicit tie-breaker or unique key. The scalar, page and count failures are distinct from two unordered row permutations. The hybrid-search aborts occurred in test worker assertions after the query failed. They do not establish server crashes.

Request logs for the scalar query, AS_TABLE membership, non-covering LEFT JOIN and hybrid candidate limit show `used_new_rbo=false` on default controls and `true` without row fallback. The scalar log with fallback disabled comes from an additional focused run. The full-text wildcard and JSON reference query also logged native execution. These counters measure the fixtures and cannot predict production slowdown.

## Investigation by failure mode

### Wrong rows and result schemas

- **Named query with ordering.** [OrderedScalarContext](../opt/kqp_ne_ut.cpp#L3295) asks for the maximum key of 1 and 2. [OffsetPk and OffsetTopSort](../opt/kqp_sort_ut.cpp#L1176) page a seven-row named relation with unique ordering. [ToTableExpression](../../../../../yql/essentials/sql/v1/translation/select_yql.cpp#L1398) lifts the sort, but [ExtractLimit and ExtractOffset](../../../../../yql/essentials/sql/v1/translation/select_yql.cpp#L1081) look on the single set item even though the select owns the bounds. Applying the limit before sorting changes which rows survive. [YQL SELECT evaluation order](https://ydb.tech/docs/en/yql/reference/syntax/select/) puts sorting first. Local patch `34be9a18ef8` targets this extraction. The INSERT SELECT fix `d12505aa497` covers a different code path.
- **Wildcard expansion.** [KQP translation](../../host/kqp_translate.cpp#L86) registers the synthetic full-text row ID and topic metadata as extra system column prefixes. [Legacy star expansion](../../../../../yql/essentials/sql/v1/translation/select.cpp#L2151) consumes them. [YqlStar expansion](../../../../../yql/essentials/core/type_ann/type_ann_sql.cpp#L3761) checks the `_yql_` prefix. Carry the configured exclusions through both qualified and unqualified stars, preserve explicit access and keep index implementation columns visible. Exercise the [digest](../digest/digest_ut.cpp#L468) and [full-text](../indexes/fulltext/kqp_fulltext_search_ut.cpp#L5752) fixtures.
- **Result type and column order.** [SecondaryNullDelete](../indexes/kqp_stream_indexes_ut.cpp#L465) compares scalar counts after writes. Check optionality and empty scalar results separately from row contents. [ScanQueryOltpAndOlap](../olap/kqp_olap_ut.cpp#L724) combines explicit columns with `t.*`. Verify the scan API’s column metadata and OrderedColumns setting to determine whether clients can rely on the previous order. The [YQL column-order rules](https://ydb.tech/docs/en/yql/reference/syntax/select/) depend on that setting.

### Specialized indexes and runtime

- **HybridRank.** Of 65 failures, 62 diagnostics say the marker could not be rewritten. Two snapshot tests aborted in worker assertions and one plan check could not find the HybridSearch node. The [legacy optimizer](../../opt/logical/kqp_opt_log.cpp#L47) rewrites a Top/TopSort using [KqpRewriteHybridRankTopSort](../../opt/logical/kqp_opt_log_indexes.cpp#L2636). In the absence of that rule a remaining marker becomes [Unwrap of an empty optional](../../../../../yql/essentials/core/peephole_opt/yql_opt_peephole_physical.cpp#L8867), which can compile and fail during execution. Detect the marker before physical lowering for an immediate guard. A native port has to handle fusion, flags, candidate limits, diagnostics and consistent snapshots across both branches.
- **JSON.** Of 61 failures, 56 failed plan index-count assertions. Two UNION ALL cases found zero index reads where two were expected. The other three concern choosing between two indexes, the full-range warning, and cache invalidation when an index becomes ready. The [RBO index chooser](../../opt/rbo/rules/push_ranges.cpp#L454) explicitly excludes GlobalJson and GlobalJsonCompact. Legacy [KqpSelectJsonIndex](../../opt/logical/kqp_opt_log_indexes.cpp#L2268) has separate predicate analysis. Reuse that logic or guard eligible JSON predicates when auto-selection is enabled. Validate parameterized predicates, multiple indexes, full-range warnings and [BUILDING → READY → DROP](../indexes/json/kqp_indexes_json_auto_select_ut.cpp#L917). Missing an EXPLAIN node alone cannot quantify extra I/O.
- **Zero-limit execution.** [SelectJsonIndex_Top](../indexes/json/kqp_indexes_json_ut.cpp#L2468) starts with `LIMIT 0`. Its [comparison helper](../indexes/json/common/kqp_indexes_json_ut_common.cpp#L204) executes a primary-key reference before the JSON index query. The WideFetch failure is on that reference path, before the auto-selection assertion. Isolate it from index selection. Local patch `8aff511890c` replaces effect-free literal zero limits with a typed empty source. Rerun the whole case after fixing the first error because the later auto-selection check may still fail.
- **Vector search.** All 12 Top-K tests check a DataShard read request. In the four HNSW cases, two observed zero cache hits instead of two and two did not see the expected rise in vector reads. The [legacy physical optimizer](../../opt/physical/kqp_opt_phy.cpp#L55) installs VectorTopK at a table read or stage. Compare actual DataShard requests with [RBO source settings](../../opt/rbo/physical_conversion/kqp_rbo_physical_source_builder.cpp#L298). Verify cache reuse and traversal for explicit HNSW views separately. A correct sorted result alone cannot show where the top K ran.

### Extra work versus a different plan

- **Read cost.** [AS_TABLE membership](../opt/kqp_sqlin_ut.cpp#L35) checks the result before counting base rows. [SecondaryIndexUsingInJoin2](../indexes/kqp_indexes_ut.cpp#L3945) needs payload after a non-covering lookup. Trace [prefix and residual predicates](../../opt/rbo/rules/rewrite_join_to_index_lookup_join.cpp#L201), [covered-filter placement](../../opt/rbo/rules/push_ranges.cpp#L899) and global versus per-shard limits. Existing top-N and parameter support has limits. [Unsorted limit propagation](../../opt/rbo/rules/propagate_limit_through_stage.cpp#L10) requires a single parent, a literal or parameter and a non-scan request. [Index top-N selection](../../opt/rbo/rules/push_ranges.cpp#L1070) starts from a compatible key order.
- **EXPLAIN and actors.** Of 42 cases in this group, 12 check phase, stage or task counts. Four wait for exactly three compute actors and observed four. The remaining 26 involve plan fields, operator shape or statistics. [ReverseOptimized](../opt/kqp_sort_ut.cpp#L10) checks the physical AST before checking JSON. The new [read serializer](../../opt/rbo/explain/kqp_operator_explain.cpp#L105) uses `SortDirection`, `Limit` for literals and `ReadRanges`. Legacy clients can expect `Reverse`, `ReadLimit` and `ReadRange`. Separate an API compatibility decision from physical performance. For [termination tests](../query/kqp_limits_ut.cpp#L1132) derive the actor set from the actual execution and still require all terminal events.
- **Windows and joins.** [Window tests](../opt/kqp_partitions_by_keys_sort_ut.cpp#L31) assert specific AST operators before executing some queries. The [new window builder](../../opt/rbo/physical_conversion/kqp_rbo_physical_window_builder.cpp#L1537) sorts partitions directly. Test each switch with both values and validate pruning, spilling and actual results before changing expectations. Keep tests designed to exercise specific legacy operators pinned to that path and add native equivalents.
- **Ordering and join elimination.** [LeftJoinOnRightTableOverIndex](../join/index_lookup/kqp_index_lookup_join_ut.cpp#L1091) has no ORDER BY. The view fixture fails on [in_subquery](../view/input/cases/in_subquery/etalon_query.sql), also unordered. Its SELECT from the view logged a YQL retry on unsupported SqlProject. For both tests I compared the actual and expected row multisets from both failed runs. All four comparisons matched. Compare multisets or make ordering explicit. Where unused outer inputs disappear, verify duplicates and null extension before accepting fewer reads.
- **Runtime contracts.** [OnlineRO](../tx/kqp_locks_tricky_ut.cpp#L606) inspects a DataShard request snapshot for two reads of one key. A changed snapshot establishes a different execution path. It does not by itself prove a consistency violation. Validate both inconsistent-read modes under concurrent writes. Treat memory error status as a client retry contract and verify partial-scan warning delivery at the compute actor.

## How much ran on the new optimizer

I checked request logs from the paired reruns for a change in `used_new_rbo`. In **134 of the 261** reproduced cases, at least one identical SQL string had only `false` on the default run and only `true` on the repeat. **196 of 261** repeats logged at least one uncached SQL request on the new optimizer. Both counts use nonempty request text and an explicit `compile_from_cache=false`, with the serial rerun taking precedence. The final two inventory columns count distinct SQL strings per case under those rules. A zero can mean the test failed during EXPLAIN, the request log was incomplete, or a request used the cache. A match can include fixture setup. These counts show where a change of path was observed, without assigning every failed assertion to a particular query.

I also scanned stderr for all 16,197 named cases from the initial run. **12,313** cases logged at least one retry with YQL, including **12,057** that passed. These 85,941 log entries include fixture setup, DML, expected errors and repeated requests. They cannot establish a query-level fallback rate. Each log line is assigned to the first recognized reason.

| Retry message or pattern | Log entries | Cases containing it |
| --- | ---: | ---: |
| DML | 37,593 | 9,274 |
| Could not expand an explicit index read | 23,982 | 908 |
| `__ydb_parent` | 3,669 | 98 |
| `YqlSelect` | 3,378 | 574 |
| Expected an RBO query root | 2,535 | 302 |
| Unsupported callable | 1,457 | 357 |
| Unexpected result limit | 148 | 60 |
| Row-table flag | 136 | 51 |
| Forced legacy optimizer | 5 | 4 |
| Multiple statements | 4 | 4 |
| Other | 13,034 | 5,283 |

The 51 cases still logging row fallback include tests with explicit policy and fixtures that build a server directly, such as [null reads](../data/kqp_read_null_ut.cpp#L86) and [query tracing](../tracing/kqp_query_trace_ut.cpp#L45). These paths explain why this test hook cannot certify a global default change. Verify them with the actual protobuf default before rollout.

## Release checks

1. Reproduce the result and execution failures with fallback disabled, including both scalar and paged reads, empty inputs, mixed storage, and explicit access to hidden columns. Verify result metadata as well as values. For a strict native test set **all four** fallback flags false and assert the compiler counters and final optimizer. Keep separate tests with production retry policy.
2. Where native behavior is missing, reject only the affected query shape during compilation, before lowering or execution. Verify the default retry returns the expected result or diagnostic and that disabling retries yields a clear compile error. Test mixed queries and statements together. Preserve explicit `VIEW PRIMARY KEY`, explicit index requests and disabled feature flags.
3. For each changed plan assertion, keep result checks and an invariant such as reads by table, index choice, sorted source, or terminal actors. Compare legacy and new paths on the same input. A renamed field can be adapted. A full scan replacing an index probe needs a performance decision.
4. Replay representative row queries and compare result schemas, ordered rows where defined, errors, reads, partitions, compile CPU and p95/p99 latency. Include cold and cached plans and skewed key distributions. Obtain workload frequencies before assigning traffic impact.
5. Canary the row setting on a small set of clusters or tenants. The global rollout ratio affects other workloads too. Monitor [Compilation/NewRBO/Success and Failed](../../counters/kqp_counters.cpp#L251), final [used_new_rbo](../../session_actor/kqp_log_query.cpp#L115), retry reasons, execution failures, read amplification and tail latency. Any incorrect result, exposed internal field, or unexplained execution failure blocks expansion. Roll back with `EnableFallbackOnRowTables=true` and check recompilation.

## Detailed groups

| Problem | Cases | Representative test |
| --- | ---: | --- |
| Wrong ordered scalar / pagination result | 3 | `KqpNewEngine::OrderedScalarContext` |
| Hidden system column in SELECT * | 2 | `Digest::CommandIgnoresExtraSystemColumnPrefixes` |
| Scalar COUNT result nullability | 1 | `KqpStreamIndexes::SecondaryNullDelete` |
| Column order in mixed row/column query | 1 | `KqpOlap::ScanQueryOltpAndOlap` |
| Runtime execution / request failed | 1 | `KqpJsonIndexes::SelectJsonIndex_Top` |
| Read consistency / snapshot request | 1 | `KqpLocksTricky::TestSnapshotWithOnlineROOneShard-AllowInconsistentReads` |
| Memory-limit error status | 2 | `KqpLimits::ComputeActorMemoryAllocationFailureQueryService+EnableComputeSchedulerMemory` |
| System-view warning delivery | 1 | `KqpSystemView::CompileCacheWarmupAggregatePartialPeerFailure` |
| Hybrid search rewrite and diagnostics | 65 | `KqpHybridSearch::ArgumentOrderDoesNotMatter` |
| JSON index selection and diagnostics | 61 | `KqpJsonIndexes::AlterTableJsonIndex_PK_Int32` |
| Vector Top-K pushdown to DataShard | 12 | `KqpKnn::BFloat16VectorKnnPushdown` |
| Vector index traversal and cache | 4 | `KqpHnswIndexes::HnswFullRangeUsesCachedSettings+Parameterized` |
| Rows, bytes, partitions and lookup work | 16 | `KqpCost::AAARangeFullScan` |
| Lookup operator selection or reporting | 8 | `KqpIndexLookupJoin::StreamLookupJoin_RowSeqNoCollision_Repro` |
| Read limit / ordering pushdown | 7 | `KqpIndexes::AutoSelectIndexWithParameterizedLimitOffset` |
| Secondary index filter pushdown | 2 | `KqpIndexMetadata::TestNoReadFromMainTableBeforeJoin` |
| Mixed row/column filter pushdown | 1 | `KqpOlap::PushdownColumnTableAndJoinRawTable` |
| Window implementation and configuration | 13 | `KqpPartitionsByKeysSort::NarrowWindowAggregateInputDropsUnusedColumn` |
| Scalar hash join selection | 3 | `KqpScalarHashJoin::ComplexKeys` |
| Constant folding | 1 | `KqpConstantFolding::ApplyFoldingUdf` |
| Physical plan, EXPLAIN and statistics | 42 | `KqpMergeCn::SortBy_PK_Uint64_Desc` |
| Reverse-order plan representation | 8 | `KqpSort::ReverseEightShardOptimized` |
| Unused outer-join input eliminated | 4 | `KqpFlipJoin::Right_1` |
| Order-sensitive result assertion | 2 | `KqpIndexLookupJoin::LeftJoinOnRightTableOverIndex` |

## Reproduction and interpretation

The only effective difference from main after rebasing is the TKikimrRunner test hook. While replaying the streaming commit, I moved its conflicting field number from 161 to 164. The following revert removed that field, leaving the proto identical to main. The grouped projection change was already on main. The two candidate fixes discussed above pass `git apply --check` individually on this branch. Neither was applied or counted as a fix.

Run the suite from the repository root at `947b4e21a98` with the test hook present.

```bash
./ya make --build relwithdebinfo -DUSER_LDFLAGS=-Wl,--strip-debug -tA -k \
    --retest --test-threads=24 --test-env=KQP_UT_ROW_RBO_AUDIT=row \
    --jsonl-report=/tmp/kqp-row-full.jsonl ydb/core/kqp/ut 2>&1 | tail -n 40
```

For a focused comparison, replace the target with `ydb/core/kqp/ut/opt` and add `-F 'KqpNewEngine::OrderedScalarContext'` and `--test-param=KQP_LOG_KQP_REQUEST=DEBUG`. Omit the audit environment setting for the default and use distinct report paths.

I compared the same built executables directly in isolated temporary directories, using four workers for failed cases and two for cases missing from the runner output. Each process ran a single named test with request logging enabled. I enumerated all 73 binaries with `--list-verbose` to identify missing cases.

In the TSV, MISSING means the initial output lacked the name. ABORT means a test process ended with SIGABRT. The follow-up columns take precedence when populated. Three cases needed a serial pair to confirm the same failure and a passing control. These were `ManyPartitionsSorting`, `StreamLookupStats+StreamLookupJoin` and `TwoJsonIndexes_DifferentColumns_SingleColumnPredicates`. The follow-up columns also include a fourth serial check for a port collision and three Ya tests run with the datastreams environment. Running the history replay binary outside that environment failed during setup with a null format argument. Only the Ya results count for this test. Short diagnostics are extracted from test assertions or summarized from logs. Passing tests that already force one optimizer do not establish coverage of the setting change.
