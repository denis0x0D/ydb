# Resuming the KQP row-table fallback work

The goal is to turn off `EnableFallbackOnRowTables` while keeping the new RBO enabled. **Keep the current production default until the correctness failures are fixed or caught at compile time.** A successful compilation can still return wrong rows, expose a hidden column or fail at execution. The general YQL retry cannot recover those cases.

## Baseline on December 15, 2026

The audit used `rbo/row-table-fallback-audit` at `947b4e21a98`, rebased onto `main` at `72e4ed4ff7e`. The only effective code change is a [test hook](../common/kqp_ut_common.cpp#L226) that sets row fallback to false for an unset field when `KQP_UT_ROW_RBO_AUDIT=row`. Explicit overrides and other harnesses can still use fallback.

Across 73 targets and 16,217 distinct cases, **261 test variants in 24 problem groups** failed twice with row fallback disabled and passed a default control. Filter the [case inventory](row_table_fallback_cases.tsv) to `disposition = reproduced` for this baseline. The [full report](row_table_fallback_audit.md) explains the four excluded failures, measured read costs, retry coverage and effort by work item.

## First steps

1. Check whether the current branch already contains the changes from `34be9a18ef8` for named ORDER BY with LIMIT and `8aff511890c` for literal LIMIT 0. Both patches passed an applicability check on the audited revision. Neither was applied or tested as a fix.
2. Compare `KqpNewEngine::OrderedScalarContext`, `KqpSort::OffsetPk`, `KqpSort::OffsetTopSort` and `KqpJsonIndexes::SelectJsonIndex_Top` in both modes. Verify actual rows, then check wildcard visibility and result metadata. Use the [reproduction instructions](row_table_fallback_audit.md#reproduction-and-interpretation).
3. Decide how to handle unsupported queries. Hybrid search and JSON index selection account for 126 cases. Budget **27–51 engineer-days** if narrow compile-time guards can safely route unsupported queries to YQL, or **57–104 engineer-days** for native coverage of the observed read workload. These are alternative estimates.
4. Compare actual reads, partitions and index usage before changing plan assertions. Repeat the suite against the proposed default and follow the [release checks](row_table_fallback_audit.md#release-checks) before rollout.
