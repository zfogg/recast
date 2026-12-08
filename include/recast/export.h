#pragma once

#if defined(_WIN32) && defined(RECAST_BUILD_SHARED)
#define RECAST_API __declspec(dllexport)
#elif !defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
#define RECAST_API __attribute__((visibility("default")))
#else
#define RECAST_API
#endif
