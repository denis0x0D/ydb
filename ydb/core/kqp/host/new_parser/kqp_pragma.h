#pragma once

#include "kqp_name_resolver.h"

#include <functional>

namespace NYql {
class TExprNode;
struct TExprContext;
struct TTypeAnnotationContext;
}

namespace NKikimr::NKqp::NNewYql {

// Apply literal provider configuration in source order, using the same
// transformers and policies as the legacy frontend. Call before metadata IO
// and annotation. Does not mark the legacy pipeline's Configure step done.
bool ApplyProviderPragmas(const TScriptAST& script, const TProviderPragmas& pragmas,
    NYql::TExprContext& ctx, NYql::TTypeAnnotationContext& types,
    const std::function<void(const NYql::TExprNode&)>& onConfigure = {});

} // namespace NKikimr::NKqp::NNewYql
