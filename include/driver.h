#pragma once

#include "recast/export.h"

#include "clang_support.h"
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace defer_tool {

/** Options used to parse and transform a translation unit. */
struct DriverOptions {
  std::filesystem::path compilation_database;
  std::filesystem::path header_overlay;
  std::filesystem::path materialized_headers_root;
  std::filesystem::path materialized_source_root;
  std::vector<std::filesystem::path> protected_paths;
  std::vector<std::string> clang_arguments;
  bool preamble = false;
  bool enable_defer = true;
  bool enable_closures = false;
};

/** The generated output path and source files that affect it. */
struct FileDependencies {
  std::filesystem::path output;
  std::set<std::string> inputs;
};

/** Transformed source contents and the dependencies used to produce them. */
struct TransformResult {
  FileDependencies dependencies;
  std::string contents;
};

/** Read a file as bytes, throwing on failure. */
RECAST_API std::string read_file(const std::filesystem::path &path);
RECAST_API std::vector<std::string> compilation_arguments(const std::filesystem::path &database,
                                                          const std::filesystem::path &output,
                                                          const std::filesystem::path &source);
/** Add the default Clang resource directory when no explicit one is supplied. */
RECAST_API void add_default_resource_dir(std::vector<std::string> &arguments);
RECAST_API void write_if_changed(const std::filesystem::path &path, const std::string &contents);
RECAST_API std::filesystem::path loaded_libclang_path();
RECAST_API void verify_libclang(const std::filesystem::path &requested);
RECAST_API FileDependencies transform_file(ClangIndex &index, const std::filesystem::path &source,
                                           const std::filesystem::path &output, const DriverOptions &options);
RECAST_API TransformResult transform_content(ClangIndex &index, const std::filesystem::path &source,
                                             const std::filesystem::path &output, std::string content,
                                             const DriverOptions &options);
RECAST_API std::string inspect_file(ClangIndex &index, const std::filesystem::path &source, unsigned line,
                                    const DriverOptions &options, bool show_transformed);
RECAST_API void write_depfile(const std::filesystem::path &path, const std::vector<FileDependencies> &files);
RECAST_API void write_dependency_stamp(const FileDependencies &file);
RECAST_API bool validate_header_overlay(const std::filesystem::path &overlay, const FileDependencies &file);

} // namespace defer_tool
