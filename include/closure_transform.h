#pragma once

#include "recast/export.h"

#include <clang-c/Index.h>
#include <string>

namespace defer_tool {

/** Lower the supported borrowed closure source syntax and direct calls. */
RECAST_API std::string transform_closures(const std::string &source);

/** Lower borrowed closures including callback function/context lowering using Clang AST types. */
RECAST_API std::string transform_closures(CXTranslationUnit unit, const std::string &path, const std::string &source);

} // namespace defer_tool
