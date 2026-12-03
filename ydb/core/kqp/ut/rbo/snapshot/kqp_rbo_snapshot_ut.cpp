#include <ydb/core/kqp/ut/common/kqp_ut_common.h>

#include <ydb/core/kqp/common/events/events.h>
#include <ydb/core/kqp/common/simple/services.h>
#include <ydb/core/kqp/common/simple/user_request_context.h>
#include <ydb/core/kqp/host/kqp_transform.h>
#include <ydb/core/kqp/opt/kqp_opt.h>
#include <ydb/core/kqp/opt/rbo/kqp_rbo_snapshot.h>
#include <ydb/core/kqp/opt/rbo/kqp_rbo_transformer.h>
#include <ydb/core/kqp/provider/yql_kikimr_provider.h>
#include <ydb/core/kqp/provider/yql_kikimr_settings.h>
#include <ydb/core/kqp/query_data/kqp_prepared_query.h>
#include <ydb/core/kqp/ut/rbo/kqp_rbo_yql_workload_helpers.h>
#include <ydb/library/yql/dq/type_ann/dq_type_ann.h>
#include <yql/essentials/core/type_ann/type_ann_expr.h>
#include <yql/essentials/core/yql_expr_optimize.h>
#include <yql/essentials/minikql/invoke_builtins/mkql_builtins.h>
#include <yql/essentials/minikql/mkql_function_registry.h>
#include <yql/essentials/providers/common/transform/yql_visit.h>

#include <algorithm>
#include <array>

namespace NKikimr::NKqp {

using namespace NYdb;
using namespace NKikimr::NKqp::NYqlTests;

namespace {

constexpr std::array<ui32, 3> BenchmarkQueryCount{22, 99, 43};

// The new RBO continues every plan from its own pre-CBO snapshot.
const TString RoundTripPragma = "PRAGMA ydb.OptRboSnapshotRoundTrip = \"true\";\n";

struct TExplained {
    TString Plan;
    TString Ast;
};

NYql::TExprNode::TPtr ParsePhysicalAst(const TString& text, NYql::TExprContext& ctx, const TString& label) {
    auto ast = NYql::ParseAst(text);
    UNIT_ASSERT_C(ast.IsOk(), label << " could not be parsed: " << ast.Issues.ToString());
    NYql::TExprNode::TPtr root;
    UNIT_ASSERT_C(NYql::CompileExpr(*ast.Root, root, ctx, nullptr, nullptr),
        label << " could not be compiled: " << ctx.IssueManager.GetIssues().ToString());

    // Number distinct stages by their first occurrence so output references still identify their producer.
    using NYql::NDq::TDqStageSettings;
    using NYql::NNodes::TDqStageBase;
    ui32 stageNumber = 0;
    NYql::VisitExpr(root, [&](const NYql::TExprNode::TPtr& node) {
        if (TDqStageBase::Match(node.Get())) {
            const auto stageId = ToString(++stageNumber);
            auto& settings = node->ChildRef(TDqStageBase::idx_Settings);
            auto items = settings->ChildrenList();
            for (auto& item : items) {
                const auto name = item->Head().Content();
                if (name == TDqStageSettings::LogicalIdSettingName || name == TDqStageSettings::IdSettingName) {
                    const auto& id = item->Tail();
                    item = ctx.ChangeChild(*item, 1, ctx.NewAtom(id.Pos(), stageId, id.Flags()));
                }
            }
            settings = ctx.ChangeChildren(*settings, std::move(items));
        }
        return true;
    });
    return root;
}

void NormalizePlanStageGuids(NJson::TJsonValue& value, THashMap<TString, ui32>& stageIds) {
    if (value.IsMap()) {
        auto& fields = value.GetMapSafe();
        TVector<TString> keys;
        keys.reserve(fields.size());
        for (const auto& [key, _] : fields) {
            keys.push_back(key);
        }
        std::sort(keys.begin(), keys.end());
        for (const auto& key : keys) {
            auto& child = fields.at(key);
            if (key == "StageGuid" && child.IsString()) {
                child = ToString(stageIds.emplace(child.GetStringSafe(), stageIds.size()).first->second);
            } else {
                NormalizePlanStageGuids(child, stageIds);
            }
        }
    } else if (value.IsArray()) {
        for (auto& child : value.GetArraySafe()) {
            NormalizePlanStageGuids(child, stageIds);
        }
    }
}

NJson::TJsonValue ParsePhysicalPlan(const TString& text, const TString& label) {
    NJson::TJsonValue plan;
    UNIT_ASSERT_C(NJson::ReadJsonTree(text, &plan), label << " is invalid JSON: " << text);
    THashMap<TString, ui32> stageIds;
    NormalizePlanStageGuids(plan, stageIds);
    return plan;
}

std::optional<TExplained> Explain(TKikimrRunner& kikimr, const TString& query, TString& issues) {
    auto session = kikimr.GetQueryClient().GetSession().GetValueSync().GetSession();
    auto result = session.ExecuteQuery(query, NYdb::NQuery::TTxControl::NoTx(),
        NYdb::NQuery::TExecuteQuerySettings().ExecMode(NYdb::NQuery::EExecMode::Explain)).ExtractValueSync();
    issues = result.GetIssues().ToString();
    if (!result.IsSuccess()) {
        return std::nullopt;
    }
    UNIT_ASSERT_C(result.GetStats() && result.GetStats()->GetPlan() && result.GetStats()->GetAst(), "Explain without a plan");
    return TExplained{TString(*result.GetStats()->GetPlan()), TString(*result.GetStats()->GetAst())};
}

// A query the new RBO compiles must compile to the same physical query through its snapshot.
// Returns false if the query does not compile at all.
bool AssertRoundTrips(TKikimrRunner& kikimr, const TString& name, const TString& query) {
    TString issues;
    const auto explained = Explain(kikimr, query, issues);
    if (!explained) {
        Cerr << "Not compiled, skipped: " << name << ": " << issues << Endl;
        return false;
    }

    const auto restored = Explain(kikimr, RoundTripPragma + query, issues);
    UNIT_ASSERT_C(restored, name << " fails after a snapshot round trip: " << issues);
    NYql::TExprContext expectedCtx;
    NYql::TExprContext restoredCtx;
    const auto expectedAst = ParsePhysicalAst(explained->Ast, expectedCtx, name + " baseline AST");
    const auto restoredAst = ParsePhysicalAst(restored->Ast, restoredCtx, name + " restored AST");
    const NYql::TExprNode* expectedNode = expectedAst.Get();
    const NYql::TExprNode* restoredNode = restoredAst.Get();
    UNIT_ASSERT_C(NYql::CompareExprTrees(expectedNode, restoredNode), name << " has different physical ASTs"
        << "\nBaseline: " << expectedNode->Dump() << "\nRestored: " << restoredNode->Dump());
    const auto expectedPlan = ParsePhysicalPlan(explained->Plan, name + " baseline plan");
    const auto restoredPlan = ParsePhysicalPlan(restored->Plan, name + " restored plan");
    UNIT_ASSERT_VALUES_EQUAL_C(restoredPlan, expectedPlan, name);
    return true;
}

NKikimrConfig::TAppConfig MakeAppConfig(bool serviceSpilling = false) {
    NKikimrConfig::TAppConfig appConfig;
    auto& config = *appConfig.MutableTableServiceConfig();
    config.SetEnableNewRBO(true);
    config.SetEnableNewRboPreCboSnapshot(true);
    config.SetEnableFallbackToYqlOptimizer(false);
    config.SetEnableFallbackOnDML(false);
    config.SetEnableFallbackOnRowTables(false);
    config.SetEnableInlineJoinFiltersAfterCBO(false);
    config.SetEnableFallbackOnMultipleStatements(false);
    config.SetAllowOlapDataQuery(true);
    config.SetDefaultLangVer(NYql::GetMaxLangVersion());
    config.SetBackportMode(NKikimrConfig::TTableServiceConfig_EBackportMode_All);
    config.SetEnableQueryServiceSpilling(serviceSpilling);
    return appConfig;
}

void AssertBenchmarkRoundTrips(EBenchType type, bool columnStore) {
    TKikimrRunner kikimr(TKikimrSettings(MakeAppConfig()).SetWithSampleTables(false));
    auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
    CreateTablesFromPath(session, BenchmarkSchemaPathPrefix[type], BenchmarkSchemaPath[type], columnStore);

    // Same prelude as the benchmark workload tests.
    const TString prelude = R"(
        $to_decimal = ($x) -> { return cast($x as Decimal(12, 2)); };
        $to_decimal_max_precision = ($x) -> { return cast($x as Decimal(35, 2)); };
        $round = ($x,$y) -> {return $x;};
    )";

    ui32 compiled = 0;
    for (ui32 id = 1; id <= BenchmarkQueryCount[type]; ++id) {
        const auto query = prelude + ReadBenchmarkQuery(type, id);
        compiled += AssertRoundTrips(kikimr, TStringBuilder() << "Query " << id, query);
    }
    UNIT_ASSERT_C(compiled > 0, "No benchmark query compiled");
}

// Shapes the benchmarks do not cover: effects, subqueries, grouping sets, windows,
// parameters, index lookups and shared subqueries.
void AssertQueriesRoundTrip(bool spilling) {
    NKikimrKqp::TKqpSetting spillingSetting;
    spillingSetting.SetName("_KqpEnableSpilling");
    spillingSetting.SetValue(spilling ? "true" : "false");
    TKikimrRunner kikimr(TKikimrSettings(MakeAppConfig(spilling)).SetKqpSettings({spillingSetting}).SetWithSampleTables(false));

    auto client = kikimr.GetQueryClient();
    auto created = client.ExecuteQuery(R"(
        CREATE TABLE `/Root/t1` (a Int64 NOT NULL, b String, c Int64, PRIMARY KEY (a), INDEX idx_c GLOBAL ON (c));
        CREATE TABLE `/Root/t2` (a Int64 NOT NULL, b String, c Int64, PRIMARY KEY (a));
        CREATE TABLE `/Root/t3` (a Int64 NOT NULL, b String, c Int64, PRIMARY KEY (a)) WITH (STORE = COLUMN);
    )", NYdb::NQuery::TTxControl::NoTx()).ExtractValueSync();
    UNIT_ASSERT_C(created.IsSuccess(), created.GetIssues().ToString());

    const TVector<std::pair<TString, TString>> queries = {
        {"join order limit", R"(
            SELECT t1.a, t2.b FROM `/Root/t1` AS t1 JOIN `/Root/t2` AS t2 ON t1.a = t2.a
            WHERE t1.c > 10 ORDER BY t1.a LIMIT 5 OFFSET 2;
        )"},
        {"group by having", R"(
            SELECT c, COUNT(*) AS cnt, SUM(a) AS s FROM `/Root/t1` GROUP BY c HAVING COUNT(*) > 1;
        )"},
        {"in and exists", R"(
            SELECT a FROM `/Root/t1` AS t1
            WHERE a IN (SELECT c FROM `/Root/t2`) AND EXISTS (SELECT 1 FROM `/Root/t3` AS t3 WHERE t3.a = t1.a);
        )"},
        {"scalar subquery", R"(
            SELECT a, (SELECT MAX(c) FROM `/Root/t2` AS t2 WHERE t2.a = t1.a) AS m FROM `/Root/t1` AS t1;
        )"},
        {"union all", R"(
            SELECT a, b FROM `/Root/t1` UNION ALL SELECT a, b FROM `/Root/t2`;
        )"},
        {"window", R"(
            SELECT a, SUM(c) OVER (PARTITION BY b ORDER BY a) AS s FROM `/Root/t1`;
        )"},
        {"rollup", R"(
            SELECT b, c, COUNT(*) AS cnt FROM `/Root/t1` GROUP BY ROLLUP(b, c);
        )"},
        {"distinct", R"(
            SELECT DISTINCT b FROM `/Root/t1`;
        )"},
        {"index lookup", R"(
            SELECT a, b FROM `/Root/t1` WHERE c = 5;
        )"},
        {"key range", R"(
            SELECT b FROM `/Root/t1` WHERE a BETWEEN 3 AND 7;
        )"},
        {"parameter", R"(
            DECLARE $p AS Int64;
            SELECT a FROM `/Root/t1` WHERE a = $p;
        )"},
        {"column store aggregate", R"(
            SELECT b, COUNT(DISTINCT c) AS d FROM `/Root/t3` GROUP BY b;
        )"},
        {"column store filter", R"(
            SELECT a FROM `/Root/t3` WHERE b LIKE '%x%' AND c > 3;
        )"},
        {"shared subquery", R"(
            $shared = (SELECT c, COUNT(*) AS n FROM `/Root/t1` GROUP BY c);
            SELECT l.c, l.n + r.n AS n FROM $shared AS l JOIN $shared AS r ON l.c = r.c;
        )"},
        {"upsert select", R"(
            UPSERT INTO `/Root/t2` SELECT a, b, c FROM `/Root/t1` WHERE c > 100;
        )"},
        {"insert values", R"(
            INSERT INTO `/Root/t2` (a, b, c) VALUES (1000, 'z', 1);
        )"},
        {"update", R"(
            UPDATE `/Root/t2` SET b = 'x' WHERE a = 1;
        )"},
        {"delete", R"(
            DELETE FROM `/Root/t2` WHERE a > 5;
        )"},
    };

    ui32 compiled = 0;
    for (const auto& [name, query] : queries) {
        compiled += AssertRoundTrips(kikimr, name, "PRAGMA YqlSelect = 'force';\n" + query);
    }
    UNIT_ASSERT_C(compiled > 0, "No query compiled");
}

} // anonymous namespace

Y_UNIT_TEST_SUITE(KqpRboSnapshot) {
    Y_UNIT_TEST(RestoreSkipsRewriteSelect) {
        NYql::TExprContext ctx;
        const auto pos = ctx.AppendPosition({});
        auto root = MakeIntrusive<TOpRoot>(MakeIntrusive<TOpEmptySource>(pos), pos, TOrderedIUs<TString>{});
        root->PlanProps.ResultIndex = 0;
        NKikimrKqpRbo::TPreCboSnapshot snapshot;
        *snapshot.AddRoots() = SerializePlanRoot(*root, ctx);
        // A view can be a dependency even when the saved plan no longer refers to it.
        auto& view = *snapshot.AddSchemaDependencies();
        view.SetCluster("cluster");
        view.SetPath("/Root/view");
        view.SetOwnerId(1);
        view.SetTableId(2);
        view.SetSchemaVersion(3);

        auto registry = NMiniKQL::CreateFunctionRegistry(NMiniKQL::CreateBuiltinRegistry());
        auto config = MakeIntrusive<NYql::TKikimrConfiguration>();
        config->FeatureFlags.SetEnableColumnStatistics(false);
        config->SetEnableNewRBOPhysicalStagePeephole(false);
        auto queryCtx = MakeIntrusive<NYql::TKikimrQueryContext>(registry.Get(), CreateDefaultTimeProvider(), CreateDefaultRandomProvider());
        queryCtx->Type = NYql::EKikimrQueryType::Query;
        auto tables = MakeIntrusive<NYql::TKikimrTablesData>();
        auto& viewDescription = tables->GetOrAddTable("cluster", "/Root", "/Root/view");
        viewDescription.Metadata = MakeIntrusive<NYql::TKikimrTableMetadata>();
        viewDescription.Metadata->DoesExist = true;
        viewDescription.Metadata->Kind = NYql::EKikimrTableKind::View;
        viewDescription.Metadata->PathId = {1, 2};
        viewDescription.Metadata->SchemaVersion = 3;
        auto optimizeCtx = MakeIntrusive<NOpt::TKqpOptimizeContext>("cluster", config, queryCtx, tables, nullptr);
        auto transformCtx = MakeIntrusive<TKqlTransformContext>(config, queryCtx, tables);
        optimizeCtx->PreCboSnapshot = snapshot.SerializeAsString();
        NYql::TTypeAnnotationContext typeCtx;
        auto coreAnnotator = NYql::CreateExtCallableTypeAnnotationTransformer(typeCtx);
        auto dqAnnotator = NYql::NDq::CreateDqTypeAnnotationTransformer();
        auto kqpAnnotator = NOpt::CreateKqpTypeAnnotationTransformer("cluster", tables, config);
        const auto annotate = [&](const NYql::TExprNode::TPtr& input, NYql::TExprNode::TPtr& output, NYql::TExprContext& exprCtx) {
            if (kqpAnnotator->CanParse(*input)) {
                return kqpAnnotator->Transform(input, output, exprCtx);
            }
            if (dqAnnotator->CanParse(*input)) {
                return dqAnnotator->Transform(input, output, exprCtx);
            }
            return coreAnnotator->Transform(input, output, exprCtx);
        };
        auto annotator = NYql::CreateTypeAnnotationTransformer(
            TAutoPtr<NYql::IGraphTransformer>(NYql::CreateFunctorTransformer(annotate).Release()), typeCtx);
        auto transformer = CreateKqpNewRBOTransformer(optimizeCtx, typeCtx, std::move(annotator),
            *tables, "cluster", "/Root", nullptr, *registry, transformCtx);
        auto rewriteSelect = CreateKqpRewriteSelectTransformer(optimizeCtx, typeCtx, *transformer);

        // Only the saved plan contains a result. An empty query list exercises the fallback.
        auto input = NYql::NNodes::Build<NYql::NNodes::TKqlQueryList>(ctx, pos).Done().Ptr();
        const auto assertRestore = [&](bool expected) {
            ctx.IssueManager.Reset();
            transformCtx->Reset();
            rewriteSelect->Rewind();
            transformer->Rewind();
            NYql::TExprNode::TPtr rewritten;
            UNIT_ASSERT_C(rewriteSelect->Transform(input, rewritten, ctx) == NYql::IGraphTransformer::TStatus::Ok,
                ctx.IssueManager.GetIssues().ToString());
            UNIT_ASSERT(rewritten == input);
            NYql::TExprNode::TPtr output;
            const auto status = transformer->Transform(rewritten, output, ctx);
            const auto expectedStatus = expected ? NYql::IGraphTransformer::TStatus::Ok : NYql::IGraphTransformer::TStatus::Error;
            UNIT_ASSERT_C(status == expectedStatus, ctx.IssueManager.GetIssues().ToString());
            UNIT_ASSERT_VALUES_EQUAL(output && NYql::NNodes::TKqpPhysicalQuery::Match(output.Get()), expected);
        };

        assertRestore(true);
        viewDescription.Metadata->SchemaVersion = 4;
        assertRestore(false);
        viewDescription.Metadata->SchemaVersion = 3;
        viewDescription.Metadata->PathId = {1, 5};
        assertRestore(false);
        tables->Reset();
        assertRestore(false);
    }

    Y_UNIT_TEST_TWIN(CompileResponseSnapshotFlag, SnapshotEnabled) {
        auto appConfig = MakeAppConfig();
        appConfig.MutableTableServiceConfig()->SetEnableNewRboPreCboSnapshot(SnapshotEnabled);
        TKikimrRunner kikimr(TKikimrSettings(appConfig).SetWithSampleTables(false).SetUseRealThreads(false));
        const auto created = kikimr.RunCall([&] {
            return kikimr.GetQueryClient().ExecuteQuery(
                "CREATE TABLE `/Root/snapshot_input` (id Int64 NOT NULL, PRIMARY KEY (id));",
                NYdb::NQuery::TTxControl::NoTx()).ExtractValueSync();
        });
        UNIT_ASSERT_C(created.IsSuccess(), created.GetIssues().ToString());

        const TString query = "SELECT id FROM `/Root/snapshot_input` WHERE id = 1;";
        bool receivedPreparedQuery = false;
        bool usedNewRbo = false;
        std::optional<TString> snapshotBytes;
        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        const auto compileService = runtime.GetLocalServiceId(MakeKqpCompileServiceID(runtime.GetNodeId()));
        const auto observer = runtime.AddObserver<TEvKqp::TEvCompileResponse>([&](TEvKqp::TEvCompileResponse::TPtr& ev) {
            const auto& response = *ev->Get();
            const auto& result = *response.CompileResult;
            if (ev->Recipient == compileService && result.Query && result.Query->Text() == query) {
                receivedPreparedQuery = bool(result.PreparedQuery);
                usedNewRbo = result.UsedNewRbo;
                snapshotBytes = response.PreCboSnapshot;
            }
        });

        TString issues;
        const auto explained = kikimr.RunCall([&] { return Explain(kikimr, query, issues); });
        UNIT_ASSERT_C(explained, issues);
        UNIT_ASSERT_C(receivedPreparedQuery, "The compile actor did not return a prepared query to the compile service");
        UNIT_ASSERT(usedNewRbo);
        UNIT_ASSERT_VALUES_EQUAL(snapshotBytes.has_value(), SnapshotEnabled);
        if (snapshotBytes) {
            NKikimrKqpRbo::TPreCboSnapshot snapshot;
            UNIT_ASSERT(snapshot.ParseFromString(*snapshotBytes));
            UNIT_ASSERT_VALUES_EQUAL(snapshot.RootsSize(), 1);
            UNIT_ASSERT_VALUES_EQUAL(snapshot.SchemaDependenciesSize(), 1);
            const auto& table = snapshot.GetSchemaDependencies(0);
            UNIT_ASSERT_VALUES_EQUAL(table.GetPath(), "/Root/snapshot_input");
            UNIT_ASSERT(table.GetSchemaVersion() > 0);
        }
    }

    Y_UNIT_TEST(CompileResponseSnapshotFlagRecompile) {
        TKikimrRunner kikimr(TKikimrSettings(MakeAppConfig()).SetWithSampleTables(false).SetUseRealThreads(false));
        auto execute = [&](const TString& sql) {
            auto result = kikimr.RunCall([&] {
                return kikimr.GetQueryClient().ExecuteQuery(sql, NYdb::NQuery::TTxControl::NoTx()).ExtractValueSync();
            });
            UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
        };
        execute("CREATE TABLE `/Root/snapshot_recompile` (id Int64 NOT NULL, PRIMARY KEY (id));");

        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        const auto service = MakeKqpCompileServiceID(runtime.GetNodeId());
        const auto edge = runtime.AllocateEdgeActor();
        auto guc = std::make_shared<TGUCSettings>();
        auto context = MakeIntrusive<TUserRequestContext>("snapshot-recompile", "/Root", "snapshot-recompile");
        TIntrusiveConstPtr<NACLib::TUserToken> token = new NACLib::TUserToken("root@builtin", {});
        TMaybe<TKqpQueryId> query = TKqpQueryId(TString(DefaultKikimrPublicClusterName), "/Root", "", "root@builtin",
            "DECLARE $id AS Int64; SELECT * FROM `/Root/snapshot_recompile` WHERE id = $id;",
            TKqpQuerySettings(NKikimrKqp::QUERY_TYPE_SQL_GENERIC_QUERY), nullptr, *guc);

        auto receive = [&] {
            auto response = runtime.GrabEdgeEvent<TEvKqp::TEvCompileResponse>(edge, TDuration::Seconds(30));
            UNIT_ASSERT(response && response->Get()->CompileResult);
            auto result = response->Get()->CompileResult;
            UNIT_ASSERT_VALUES_EQUAL_C(result->Status, Ydb::StatusIds::SUCCESS, result->Issues.ToString());
            UNIT_ASSERT(result->PreparedQuery && result->PreCboSnapshot);
            UNIT_ASSERT_VALUES_EQUAL(result->PreparedQuery->GetParameters().size(), 1);
            return result;
        };
        runtime.Send(new IEventHandle(service, edge, new TEvKqp::TEvCompileRequest(
            token, "", Nothing(), std::move(query), true, false, TInstant::Max(), nullptr, guc, Nothing(),
            std::make_shared<std::atomic<bool>>(true), context)));
        const auto initial = receive();
        UNIT_ASSERT(!initial->SqlParsingSkipped);

        auto recompile = [&] {
            runtime.Send(new IEventHandle(service, edge, new TEvKqp::TEvRecompileRequest(
                token, "", initial->Uid, Nothing(), false, TInstant::Max(), nullptr, guc, Nothing(),
                std::make_shared<std::atomic<bool>>(true), context)));
            auto result = receive();
            UNIT_ASSERT(result->SqlParsingSkipped);
            return result;
        };
        const auto restored = recompile();
        UNIT_ASSERT_VALUES_EQUAL(restored->PreCboSnapshot->Bytes, initial->PreCboSnapshot->Bytes);

        // The translated expression still expands SELECT * against the current schema.
        execute("ALTER TABLE `/Root/snapshot_recompile` ADD COLUMN data String;");
        const auto refreshed = recompile();
        UNIT_ASSERT_UNEQUAL(refreshed->PreCboSnapshot->Bytes, initial->PreCboSnapshot->Bytes);
        const auto& physical = refreshed->PreparedQuery->GetPhysicalQuery();
        UNIT_ASSERT_VALUES_EQUAL(physical.GetResultBindings(0).GetResultSetMeta().columns_size(), 2);
    }

    Y_UNIT_TEST_TWIN(TPCH, ColumnStore) {
        AssertBenchmarkRoundTrips(EBenchType::TPCH, ColumnStore);
    }

    Y_UNIT_TEST_TWIN(TPCDS, ColumnStore) {
        AssertBenchmarkRoundTrips(EBenchType::TPCDS, ColumnStore);
    }

    Y_UNIT_TEST_TWIN(ClickBench, ColumnStore) {
        AssertBenchmarkRoundTrips(EBenchType::CLICKBENCH, ColumnStore);
    }

    Y_UNIT_TEST_TWIN(Queries, Spilling) {
        AssertQueriesRoundTrip(Spilling);
    }
}

} // namespace NKikimr::NKqp
