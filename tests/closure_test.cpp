#include "api.h"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <llvm/Support/Process.h>
#include <llvm/Support/Program.h>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int compile_and_run_c(const std::string &name, const std::string &transformed_c) {
  namespace fs = std::filesystem;
  const auto dir = fs::path(RECAST_TEST_BUILD_DIR) /
                   ("recast-closure-run-" + name + "-" + std::to_string(llvm::sys::Process::getProcessId()));
  fs::create_directories(dir);
  const auto src = dir / (name + ".c");
  const auto exe = dir / (name +
#ifdef _WIN32
                          ".exe"
#else
                          ""
#endif
  );
  {
    std::ofstream out(src, std::ios::binary);
    out << transformed_c;
  }

  std::string clang_path = RECAST_TEST_CLANG;
  if (clang_path.empty()) {
    auto found = llvm::sys::findProgramByName("clang");
    REQUIRE(found);
    clang_path = *found;
  }

  const std::string src_str = src.string();
  const std::string exe_str = exe.string();
  std::vector<llvm::StringRef> args = {clang_path, "-std=c17", "-g", "-I" RECAST_TEST_INCLUDE,
                                       src_str, "-o", exe_str};
  std::string err;
  const int compile_rc = llvm::sys::ExecuteAndWait(clang_path, args, std::nullopt, {}, 0, 0, &err);
  INFO("clang error: " << err);
  REQUIRE(compile_rc == 0);

  std::vector<llvm::StringRef> run_args = {exe_str};
  std::string run_err;
  const int run_rc = llvm::sys::ExecuteAndWait(exe_str, run_args, std::nullopt, {}, 0, 0, &run_err);
  INFO("run_err: " << run_err);
  INFO("transformed:\n" << transformed_c);
  CHECK(run_rc == 0);
  std::error_code ec;
  fs::remove_all(dir, ec);
  return run_rc;
}

} // namespace

TEST_CASE("closure() passed as a C function pointer captures ref() and copy() state", "[closure][callback]") {
  const std::string source = R"(
#include "recast/recast.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
  uint8_t data[32];
  size_t len;
  int overflow;
} buffer_t;

static int invoke_chunks(int (*cb)(void *, const void *, size_t), void *opaque) {
  const char *a = "hello ";
  const char *b = "world";
  int rc = cb(opaque, a, strlen(a));
  if (rc != 0) return rc;
  return cb(opaque, b, strlen(b));
}

int main(void) {
  buffer_t buf = {0};
  int limit = 32;
  closure(accum, int, (void *opaque, const void *chunk, size_t n), (ref(buf), copy(limit)), {
    (void)opaque;
    if (!chunk || n == 0) {
      return 0;
    }
    if (buf.len + n > (size_t)limit) {
      buf.overflow = 1;
      return -1;
    }
    memcpy(buf.data + buf.len, chunk, n);
    buf.len += n;
    return 0;
  });

  // Mutating a copy-captured variable after declaration must not affect the closure.
  limit = 1;

  int rc = invoke_chunks(accum, NULL);
  if (rc != 0) return 1;
  if (buf.overflow != 0) return 2;
  if (buf.len != 11) return 3;
  if (memcmp(buf.data, "hello world", 11) != 0) return 4;
  return 0;
}
)";

  const auto transformed = defer_tool::transform_source("callback_capture.c", source, {"-I" RECAST_TEST_INCLUDE, "-std=c17"});
  REQUIRE(transformed.find("typedef struct __recast_env_accum_0") != std::string::npos);
  REQUIRE(transformed.find("static _Thread_local __recast_env_accum_0 *__recast_tls_accum_0;") != std::string::npos);
  REQUIRE(transformed.find("static int __recast_fn_accum_0(void *opaque, const void *chunk, size_t n)") !=
          std::string::npos);
  REQUIRE(transformed.find("invoke_chunks(__recast_fn_accum_0, NULL)") != std::string::npos);
  REQUIRE(compile_and_run_c("callback_capture", transformed) == 0);
}

TEST_CASE("closure() without captures lowers to a plain static function pointer", "[closure][callback]") {
  const std::string source = R"(
#include "recast/closure.h"

static int apply(int a, int b, int (*fn)(int, int)) {
  return fn(a, b);
}

int main(void) {
  closure(mul, int, (int x, int y), (), {
    return x * y;
  });
  return apply(6, 7, mul) == 42 ? 0 : 1;
}
)";

  const auto transformed = defer_tool::transform_source("callback_nocap.c", source, {"-I" RECAST_TEST_INCLUDE, "-std=c17"});
  REQUIRE(transformed.find("static int __recast_fn_mul_0(int x, int y)") != std::string::npos);
  REQUIRE(transformed.find("_Thread_local") == std::string::npos);
  REQUIRE(transformed.find("apply(6, 7, __recast_fn_mul_0)") != std::string::npos);
  REQUIRE(compile_and_run_c("callback_nocap", transformed) == 0);
}

TEST_CASE("closure() callback supports reentrancy with closure-only header and no user defer()", "[closure][callback]") {
  const std::string source = R"(
#include "recast/closure.h"

static int run_cb(int (*cb)(int), int v) {
  return cb(v);
}

static int other_fn(int step) {
  return step + 100;
}

static int helper(int depth) {
  int total = depth * 10;
  closure(step, int, (int x), (ref(total)), {
    total += x;
    return total;
  });

  int r1 = run_cb(step, 3);
  if (depth > 0) {
    if (helper(depth - 1) != 0) return 1;
  }
  int r2 = step(4);
  if (r1 != depth * 10 + 3) return 2;
  if (r2 != depth * 10 + 7) return 3;
  {
    closure(inner, int, (int y), (ref(total)), {
      return total + y;
    });
    if (run_cb(inner, 1) != depth * 10 + 8) return 4;
  }
  int inner = 42;
  if (other_fn(inner) != 142) return 5;
  return 0;
}

int main(void) {
  return helper(2);
}
)";

  const auto transformed =
      defer_tool::transform_source("callback_reentrant_closure_only.c", source, {"-I" RECAST_TEST_INCLUDE, "-std=c17"});
  REQUIRE(transformed.find("__attribute__((cleanup(__recast_restore_step_0)))") != std::string::npos);
  REQUIRE(transformed.find("defer(") == std::string::npos);
  REQUIRE(transformed.find("static int other_fn(int step)") != std::string::npos);
  REQUIRE(transformed.find("int inner = 42;") != std::string::npos);
  REQUIRE(compile_and_run_c("callback_reentrant_closure_only", transformed) == 0);
}

TEST_CASE("closure() callback supports defer() inside body, direct calls, and reentrancy", "[closure][callback]") {
  const std::string source = R"(
#include "recast/recast.h"

static int run_cb(int (*cb)(int), int v) {
  return cb(v);
}

static int helper(int depth) {
  int total = depth * 10;
  int cleaned = 0;
  closure(step, int, (int x), (ref(total), ref(cleaned)), {
    defer(cleaned += 1);
    total += x;
    return total;
  });

  int r1 = run_cb(step, 3);
  if (depth > 0) {
    if (helper(depth - 1) != 0) return 1;
  }
  int r2 = step(4);
  if (r1 != depth * 10 + 3) return 2;
  if (r2 != depth * 10 + 7) return 3;
  if (cleaned != 2) return 4;
  return 0;
}

int main(void) {
  return helper(2);
}
)";

  const auto transformed = defer_tool::transform_source("callback_reentrant.c", source, {"-I" RECAST_TEST_INCLUDE, "-std=c17"});
  REQUIRE(transformed.find("__defer_active_") != std::string::npos);
  REQUIRE(compile_and_run_c("callback_reentrant", transformed) == 0);
}

TEST_CASE("closure() callback rejects missing capture in scope", "[closure][callback][errors]") {
  REQUIRE_THROWS_AS(
      defer_tool::transform_source("bad_capture.c",
                                   "#include \"recast/closure.h\"\n"
                                   "static int run(int (*cb)(void)) { return cb(); }\n"
                                   "int g(void) { closure(c, int, (void), (ref(missing)), { return 0; }); "
                                   "return run(c); }\n",
                                   {"-I" RECAST_TEST_INCLUDE, "-std=c17"}),
      std::runtime_error);
}
