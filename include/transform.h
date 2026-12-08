#pragma once

#include "recast/export.h"

#include <clang-c/Index.h>
#include <functional>
#include <string>
#include <vector>

namespace defer_tool {

/** Return transformed UTF-8 bytes, or throw if cleanup cannot be preserved. */
RECAST_API std::string transform(CXTranslationUnit unit, const std::string &path, const std::string &source,
                                 bool objc = false);
/** Transform one file in a translation unit without modifying other files. */
RECAST_API std::string transform_translation_unit_file(CXTranslationUnit unit, const std::string &path,
                                                       const std::string &source, const std::string &display_path = {},
                                                       bool objc = false);
enum class WrapperKind { defer, closure };
using WrapperProbe = std::function<std::vector<std::string>(const std::string &)>;

/** Expand one pass of supported wrappers for the selected transformation. */
RECAST_API std::string expand_wrappers(CXTranslationUnit unit, const std::string &path, const std::string &source,
                                       WrapperKind kind, bool allow_other_files = false,
                                       const WrapperProbe &probe = {});
/** Explain which cleanup actions apply at a source line. */
RECAST_API std::string explain(CXTranslationUnit unit, const std::string &path, const std::string &source,
                               unsigned line, bool objc = false);
/** Show the transformed function surrounding a source line. */
RECAST_API std::string show_transformed(CXTranslationUnit unit, const std::string &path, const std::string &source,
                                        unsigned line, bool objc = false);

} // namespace defer_tool
