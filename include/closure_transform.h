#pragma once

#include "recast/export.h"

#include <string>

namespace defer_tool {

/** Lower the supported borrowed closure source syntax and direct calls. */
RECAST_API std::string transform_closures(const std::string &source);

} // namespace defer_tool
