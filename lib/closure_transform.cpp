#include "closure_transform.h"
#include "clang_support.h"
#include "clang_tokens.h"
#include "text.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace defer_tool {
namespace {

struct Capture {
  std::string name;
  bool reference;
};

struct Closure {
  std::string name;
  std::string result;
  std::string parameters;
  std::string call_parameters;
  std::vector<Capture> captures;
  std::string body;
  std::size_t begin;
  std::size_t end;
  unsigned id;
  bool used_as_value = false;
};

std::size_t matching(std::string_view source, std::size_t open, char left, char right) {
  unsigned depth = 0;
  bool string = false;
  char quote = 0;
  bool line_comment = false;
  bool block_comment = false;
  for (std::size_t i = open; i < source.size(); ++i) {
    const char c = source[i];
    const char next = i + 1 < source.size() ? source[i + 1] : 0;
    if (line_comment) {
      if (c == '\n') line_comment = false;
      continue;
    }
    if (block_comment) {
      if (c == '*' && next == '/') { block_comment = false; ++i; }
      continue;
    }
    if (string) {
      if (c == '\\') { ++i; continue; }
      if (c == quote) string = false;
      continue;
    }
    if (c == '/' && next == '/') { line_comment = true; ++i; continue; }
    if (c == '/' && next == '*') { block_comment = true; ++i; continue; }
    if (c == '"' || c == '\'') { string = true; quote = c; continue; }
    if (c == left) ++depth;
    else if (c == right && --depth == 0) return i;
  }
  throw std::runtime_error("unterminated Recast closure expression");
}

std::vector<std::string> comma_parts(std::string_view text) {
  std::vector<std::string> result;
  std::size_t begin = 0;
  unsigned parens = 0, braces = 0, brackets = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    switch (text[i]) {
    case '(': ++parens; break; case ')': --parens; break;
    case '{': ++braces; break; case '}': --braces; break;
    case '[': ++brackets; break; case ']': --brackets; break;
    case ',': if (!parens && !braces && !brackets) {
      result.emplace_back(text.substr(begin, i - begin)); begin = i + 1;
    } break;
    default: break;
    }
  }
  result.emplace_back(text.substr(begin));
  return result;
}

std::string trim(std::string value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  const auto last = value.find_last_not_of(" \t\r\n");
  return first == std::string::npos ? std::string{} : value.substr(first, last - first + 1);
}

bool in_directive(std::string_view source, std::size_t position) {
  auto line = source.rfind('\n', position);
  while (line != source.npos) {
    auto end = line;
    if (end > 0 && source[end - 1] == '\r')
      --end;
    if (end == 0 || source[end - 1] != '\\')
      break;
    line = end > 1 ? source.rfind('\n', end - 2) : source.npos;
  }
  const auto start = line == source.npos ? 0 : line + 1;
  const auto first = source.find_first_not_of(" \t", start);
  return first < position && source[first] == '#';
}

std::string identifier_from_capture(std::string value, bool &reference) {
  value = trim(value);
  const auto open = value.find('(');
  const auto close = value.rfind(')');
  if (open == std::string::npos || close <= open)
    throw std::runtime_error("Recast closure captures must use copy(name) or ref(name)");
  const auto kind = trim(value.substr(0, open));
  if (kind != "copy" && kind != "ref")
    throw std::runtime_error("Recast closure captures must use copy(name) or ref(name)");
  reference = kind == "ref";
  auto name = trim(value.substr(open + 1, close - open - 1));
  if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos ||
      std::isdigit(static_cast<unsigned char>(name.front())))
    throw std::runtime_error("Recast closure capture must name a local object");
  return name;
}

std::string parameters_for_call(std::string parameters) {
  parameters = trim(std::move(parameters));
  if (parameters == "void" || parameters.empty()) return {};
  std::vector<std::string> names;
  for (auto part : comma_parts(parameters)) {
    part = trim(std::move(part));
    std::size_t end = part.find_last_not_of(" \t\r\n*");
    if (end == std::string::npos) throw std::runtime_error("invalid Recast closure parameter");
    std::size_t begin = end;
    while (begin && (std::isalnum(static_cast<unsigned char>(part[begin - 1])) || part[begin - 1] == '_')) --begin;
    if (!std::isalnum(static_cast<unsigned char>(part[end])) && part[end] != '_')
      throw std::runtime_error("Recast closure parameters require names");
    names.push_back(part.substr(begin, end - begin + 1));
  }
  std::string result;
  for (std::size_t i = 0; i < names.size(); ++i) { if (i) result += ", "; result += names[i]; }
  return result;
}

std::string replace_captures(std::string_view body, const std::map<std::string, std::string> &replacements) {
  std::string result;
  bool line_comment = false;
  bool block_comment = false;
  bool string = false;
  char quote = 0;
  for (std::size_t i = 0; i < body.size();) {
    const char c = body[i];
    const char next = i + 1 < body.size() ? body[i + 1] : 0;
    if (line_comment) {
      result += c;
      ++i;
      if (c == '\n') line_comment = false;
      continue;
    }
    if (block_comment) {
      result += c;
      ++i;
      if (c == '*' && next == '/') { result += next; ++i; block_comment = false; }
      continue;
    }
    if (string) {
      result += c;
      ++i;
      if (c == '\\' && i < body.size()) { result += body[i++]; continue; }
      if (c == quote) string = false;
      continue;
    }
    if (c == '/' && next == '/') { result += "//"; i += 2; line_comment = true; continue; }
    if (c == '/' && next == '*') { result += "/*"; i += 2; block_comment = true; continue; }
    if (c == '"' || c == '\'') { result += c; ++i; string = true; quote = c; continue; }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      const auto begin = i++;
      while (i < body.size() && (std::isalnum(static_cast<unsigned char>(body[i])) || body[i] == '_')) ++i;
      const std::string name(body.substr(begin, i - begin));
      bool is_member = false;
      std::size_t prev = begin;
      while (prev > 0 && std::isspace(static_cast<unsigned char>(body[prev - 1]))) --prev;
      if (prev > 0 && body[prev - 1] == '.') {
        is_member = true;
      } else if (prev >= 2 && body[prev - 2] == '-' && body[prev - 1] == '>') {
        is_member = true;
      }
      if (!is_member) {
        if (const auto found = replacements.find(name); found != replacements.end()) {
          result += found->second;
          continue;
        }
      }
      result += name;
    } else {
      result += body[i++];
    }
  }
  return result;
}

unsigned brace_depth_before(std::string_view source, std::size_t end) {
  unsigned depth = 0;
  bool line_comment = false, block_comment = false, string = false;
  char quote = 0;
  for (std::size_t i = 0; i < end; ++i) {
    const char c = source[i];
    const char next = i + 1 < end ? source[i + 1] : 0;
    if (line_comment) { if (c == '\n') line_comment = false; continue; }
    if (block_comment) { if (c == '*' && next == '/') { block_comment = false; ++i; } continue; }
    if (string) { if (c == '\\') ++i; else if (c == quote) string = false; continue; }
    if (c == '/' && next == '/') { line_comment = true; ++i; continue; }
    if (c == '/' && next == '*') { block_comment = true; ++i; continue; }
    if (c == '"' || c == '\'') { string = true; quote = c; continue; }
    if (c == '{') ++depth;
    else if (c == '}' && depth) --depth;
  }
  return depth;
}

// Find the closing '}' of the lexical block enclosing `pos` (where `pos` is
// immediately after a statement inside that block).
std::size_t find_enclosing_block_end(std::string_view source, std::size_t pos) {
  unsigned depth = 0;
  bool line_comment = false, block_comment = false, string = false;
  char quote = 0;
  for (std::size_t i = pos; i < source.size(); ++i) {
    const char c = source[i];
    const char next = i + 1 < source.size() ? source[i + 1] : 0;
    if (line_comment) { if (c == '\n') line_comment = false; continue; }
    if (block_comment) { if (c == '*' && next == '/') { block_comment = false; ++i; } continue; }
    if (string) { if (c == '\\') ++i; else if (c == quote) string = false; continue; }
    if (c == '/' && next == '/') { line_comment = true; ++i; continue; }
    if (c == '/' && next == '*') { block_comment = true; ++i; continue; }
    if (c == '"' || c == '\'') { string = true; quote = c; continue; }
    if (c == '{') ++depth;
    else if (c == '}') {
      if (depth == 0) return i;
      --depth;
    }
  }
  return source.size();
}

// Check whether `closure.name` is referenced within its lexical scope
// `[closure.end, scope_end)` as a value (i.e. NOT immediately followed by `(`)
// outside strings/comments/directives.
bool is_used_as_function_pointer(std::string_view source, const Closure &closure,
                                 const std::vector<Closure> &all_closures) {
  const std::size_t scope_end = find_enclosing_block_end(source, closure.end);
  bool line_comment = false, block_comment = false, string = false;
  char quote = 0;
  for (std::size_t i = closure.end; i < scope_end;) {
    const char c = source[i];
    const char next = i + 1 < scope_end ? source[i + 1] : 0;
    if (line_comment) { if (c == '\n') line_comment = false; ++i; continue; }
    if (block_comment) { if (c == '*' && next == '/') { block_comment = false; i += 2; } else ++i; continue; }
    if (string) { if (c == '\\' && i + 1 < scope_end) i += 2; else { if (c == quote) string = false; ++i; } continue; }
    if (c == '/' && next == '/') { line_comment = true; i += 2; continue; }
    if (c == '/' && next == '*') { block_comment = true; i += 2; continue; }
    if (c == '"' || c == '\'') { string = true; quote = c; ++i; continue; }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      const auto begin = i++;
      while (i < scope_end && (std::isalnum(static_cast<unsigned char>(source[i])) || source[i] == '_')) ++i;
      if (source.substr(begin, i - begin) != closure.name) continue;
      if (in_directive(source, begin)) continue;
      // Skip if inside another closure's declaration
      bool inside_decl = false;
      for (const auto &other : all_closures) {
        if (begin >= other.begin && begin < other.end) { inside_decl = true; break; }
      }
      if (inside_decl) continue;
      // Skip struct member access `.name` or `->name`
      std::size_t prev = begin;
      while (prev > 0 && std::isspace(static_cast<unsigned char>(source[prev - 1]))) --prev;
      if ((prev > 0 && source[prev - 1] == '.') ||
          (prev >= 2 && source[prev - 2] == '-' && source[prev - 1] == '>')) {
        continue;
      }
      std::size_t after = i;
      while (after < scope_end && std::isspace(static_cast<unsigned char>(source[after]))) ++after;
      if (after >= scope_end || source[after] != '(') {
        return true;
      }
      continue;
    }
    ++i;
  }
  return false;
}

std::string normalize_path_key(const std::string &path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  auto p = fs::weakly_canonical(fs::absolute(fs::path(path), ec), ec).generic_u8string();
  if (ec || p.empty()) p = path;
#ifdef _WIN32
  std::transform(p.begin(), p.end(), p.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
#endif
  return p;
}

bool cursor_in_path(CXCursor cursor, const std::string &target_key, const std::string &raw_path) {
  CXFile file = nullptr;
  clang_getExpansionLocation(clang_getCursorLocation(cursor), &file, nullptr, nullptr, nullptr);
  if (!file) return false;
  const auto fname = consume_string(clang_getFileName(file));
  if (fname == raw_path) return true;
  return normalize_path_key(fname) == target_key;
}

std::pair<unsigned, unsigned> cursor_offsets(CXCursor cursor) {
  const auto extent = clang_getCursorExtent(cursor);
  unsigned start = 0, end = 0;
  clang_getExpansionLocation(clang_getRangeStart(extent), nullptr, nullptr, nullptr, &start);
  clang_getExpansionLocation(clang_getRangeEnd(extent), nullptr, nullptr, nullptr, &end);
  return {start, end};
}

std::string format_capture_field(CXType type, const std::string &name, bool reference) {
  if (type.kind == CXType_ConstantArray) {
    const auto elem = clang_getArrayElementType(type);
    const auto count = clang_getArraySize(type);
    const auto elem_spelling = consume_string(clang_getTypeSpelling(elem));
    if (reference) {
      return elem_spelling + " (*" + name + ")[" + std::to_string(count) + "];";
    }
    throw std::runtime_error("Recast callback closure cannot copy() array '" + name + "'; use ref(" + name + ")");
  }
  const auto spelling = consume_string(clang_getTypeSpelling(type));
  if (spelling.empty()) {
    throw std::runtime_error("Recast could not determine type for callback closure capture '" + name + "'");
  }
  if (reference) {
    return spelling + " *" + name + ";";
  }
  return spelling + " " + name + ";";
}

struct FunctionInfo {
  CXCursor cursor;
  unsigned begin = 0;
  unsigned end = 0;
  bool found = false;
};

FunctionInfo find_enclosing_function(CXTranslationUnit unit, const std::string &path, std::size_t offset) {
  FunctionInfo info{};
  const auto target_key = normalize_path_key(path);
  for (auto cursor : children(clang_getTranslationUnitCursor(unit))) {
    if (clang_getCursorKind(cursor) != CXCursor_FunctionDecl) continue;
    if (!clang_isCursorDefinition(cursor)) continue;
    if (!cursor_in_path(cursor, target_key, path)) continue;
    const auto [start, end] = cursor_offsets(cursor);
    if (start <= offset && offset < end) {
      info.cursor = cursor;
      info.begin = start;
      info.end = end;
      info.found = true;
      return info;
    }
  }
  return info;
}

std::map<std::string, CXType> collect_visible_vars(CXTranslationUnit unit, CXCursor func_cursor,
                                                   const std::string &path, std::size_t before_offset) {
  std::map<std::string, CXType> vars;
  const auto target_key = normalize_path_key(path);
  for (auto cursor : children(clang_getTranslationUnitCursor(unit))) {
    if (clang_getCursorKind(cursor) != CXCursor_VarDecl) continue;
    const auto [start, end] = cursor_offsets(cursor);
    if (cursor_in_path(cursor, target_key, path) && start >= before_offset) continue;
    const auto name = consume_string(clang_getCursorSpelling(cursor));
    if (!name.empty()) vars[name] = clang_getCursorType(cursor);
  }
  std::function<void(CXCursor)> walk = [&](CXCursor node) {
    for (auto child : children(node)) {
      const auto kind = clang_getCursorKind(child);
      if (kind == CXCursor_ParmDecl || kind == CXCursor_VarDecl) {
        const auto [start, end] = cursor_offsets(child);
        if (start < before_offset) {
          const auto name = consume_string(clang_getCursorSpelling(child));
          if (!name.empty()) vars[name] = clang_getCursorType(child);
        }
      }
      walk(child);
    }
  };
  walk(func_cursor);
  return vars;
}

struct Edit {
  std::size_t begin;
  std::size_t end;
  std::string text;
};

// Collect edits replacing identifier references to `closure.name` within its
// lexical scope `[closure.end, scope_end)` outside strings, comments,
// directives, struct member accesses, and other closure declarations.
void collect_identifier_edits(std::string_view source, const Closure &closure,
                              const std::vector<Closure> &all_closures, const std::string &replacement,
                              std::vector<Edit> &edits) {
  const std::size_t scope_end = find_enclosing_block_end(source, closure.end);
  bool line_comment = false, block_comment = false, string = false;
  char quote = 0;
  for (std::size_t i = closure.end; i < scope_end;) {
    const char c = source[i];
    const char next = i + 1 < scope_end ? source[i + 1] : 0;
    if (line_comment) { if (c == '\n') line_comment = false; ++i; continue; }
    if (block_comment) { if (c == '*' && next == '/') { block_comment = false; i += 2; } else ++i; continue; }
    if (string) { if (c == '\\' && i + 1 < scope_end) i += 2; else { if (c == quote) string = false; ++i; } continue; }
    if (c == '/' && next == '/') { line_comment = true; i += 2; continue; }
    if (c == '/' && next == '*') { block_comment = true; i += 2; continue; }
    if (c == '"' || c == '\'') { string = true; quote = c; ++i; continue; }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      const auto begin = i++;
      while (i < scope_end && (std::isalnum(static_cast<unsigned char>(source[i])) || source[i] == '_')) ++i;
      if (source.substr(begin, i - begin) != closure.name) continue;
      if (in_directive(source, begin)) continue;
      bool inside_decl = false;
      for (const auto &other : all_closures) {
        if (begin >= other.begin && begin < other.end) { inside_decl = true; break; }
      }
      if (inside_decl) continue;
      std::size_t prev = begin;
      while (prev > 0 && std::isspace(static_cast<unsigned char>(source[prev - 1]))) --prev;
      if ((prev > 0 && source[prev - 1] == '.') ||
          (prev >= 2 && source[prev - 2] == '-' && source[prev - 1] == '>')) {
        continue;
      }
      edits.push_back({begin, i, replacement});
      continue;
    }
    ++i;
  }
}

} // namespace

std::string transform_closures(const std::string &source) {
  return transform_closures(nullptr, {}, source);
}

std::string transform_closures(CXTranslationUnit unit, const std::string &path, const std::string &source) {
  std::vector<Closure> closures;
  for (std::size_t cursor = 0;;) {
    auto marker = source.find("closure", cursor);
    if (marker == std::string::npos) break;
    const bool namespaced = marker >= 7 && source.compare(marker - 7, 7, "recast_") == 0;
    if (namespaced) marker -= 7;
    auto invocation = marker + (namespaced ? 14 : 7);
    while (invocation < source.size() && std::isspace(static_cast<unsigned char>(source[invocation]))) ++invocation;
    if (invocation >= source.size() || source[invocation] != '(') {
      cursor = marker + (namespaced ? 14 : 7);
      continue;
    }
    if ((marker && is_identifier_byte(static_cast<unsigned char>(source[marker - 1]))) ||
        in_directive(source, marker)) {
      cursor = invocation + 1;
      continue;
    }
    auto open = invocation;
    if (open == std::string::npos) throw std::runtime_error("malformed closure invocation");
    const auto close = matching(source, open, '(', ')');
    const auto args = comma_parts(std::string_view(source).substr(open + 1, close - open - 1));
    if (args.size() != 5) throw std::runtime_error("closure requires five arguments");
    const auto params_open = args[2].find('('), params_close = args[2].rfind(')');
    const auto captures_open = args[3].find('('), captures_close = args[3].rfind(')');
    const auto body_open = args[4].find('{');
    if (params_open == std::string::npos || params_close <= params_open || captures_open == std::string::npos ||
        captures_close <= captures_open || body_open == std::string::npos)
      throw std::runtime_error("malformed Recast closure parameter, capture, or body list");
    const auto body_close = matching(args[4], body_open, '{', '}');
    Closure closure{};
    closure.name = trim(args[0]);
    if (closure.name.empty())
      throw std::runtime_error("Recast closure requires a name");
    closure.result = trim(args[1]);
    closure.parameters = args[2].substr(params_open + 1, params_close - params_open - 1);
    closure.begin = marker;
    closure.end = close + 1;
    closure.id = static_cast<unsigned>(closures.size());
    closure.call_parameters = parameters_for_call(closure.parameters);
    for (auto capture : comma_parts(std::string_view(args[3]).substr(captures_open + 1, captures_close - captures_open - 1))) {
      capture = trim(std::move(capture));
      if (capture.empty()) continue;
      bool reference = false;
      closure.captures.push_back({identifier_from_capture(capture, reference), reference});
    }
    closure.body = args[4].substr(body_open + 1, body_close - body_open - 1);
    closures.push_back(std::move(closure));
    cursor = close + 1;
  }

  if (closures.empty()) return source;

  for (auto &c : closures) {
    c.used_as_value = is_used_as_function_pointer(source, c, closures);
  }

  std::vector<Edit> edits;

  // 1. Lower closures used as function pointers (hoisted static function +
  //    optional _Thread_local capture environment with intrinsic cleanup).
  for (auto &c : closures) {
    if (!c.used_as_value) continue;
    if (!unit) {
      throw std::runtime_error("Recast function-pointer closures require Clang type analysis");
    }
    const auto func = find_enclosing_function(unit, path, c.begin);
    if (!func.found) {
      throw std::runtime_error("Recast closure calls are supported only inside function bodies");
    }

    const std::string fn_name = "__recast_fn_" + c.name + "_" + std::to_string(c.id);
    const std::string trimmed_params = trim(c.parameters);
    const std::string param_list = trimmed_params.empty() ? "void" : trimmed_params;

    std::string hoisted;
    std::string local_setup;

    if (c.captures.empty()) {
      hoisted = "static " + c.result + " " + fn_name + "(" + param_list + ") {\n" + c.body + "\n}\n";
      local_setup = "(void)0";
    } else {
      const auto vars = collect_visible_vars(unit, func.cursor, path, c.begin);
      const std::string env_type = "__recast_env_" + c.name + "_" + std::to_string(c.id);
      const std::string env_inst = "__recast_env_inst_" + c.name + "_" + std::to_string(c.id);
      const std::string tls_name = "__recast_tls_" + c.name + "_" + std::to_string(c.id);
      const std::string prev_name = "__recast_prev_" + c.name + "_" + std::to_string(c.id);
      const std::string restore_name = "__recast_restore_" + c.name + "_" + std::to_string(c.id);

      hoisted = "typedef struct " + env_type + " {\n";
      std::string init_list;
      std::map<std::string, std::string> capture_map;
      for (std::size_t i = 0; i < c.captures.size(); ++i) {
        const auto &cap = c.captures[i];
        const auto found = vars.find(cap.name);
        if (found == vars.end()) {
          throw std::runtime_error("Recast closure capture '" + cap.name + "' was not found in scope");
        }
        hoisted += "  " + format_capture_field(found->second, cap.name, cap.reference) + "\n";
        if (i) init_list += ", ";
        init_list += cap.reference ? ("&" + cap.name) : cap.name;
        capture_map.emplace(cap.name, cap.reference ? ("(*__recast_env->" + cap.name + ")")
                                                    : ("(__recast_env->" + cap.name + ")"));
      }
      hoisted += "} " + env_type + ";\n";
      hoisted += "static _Thread_local " + env_type + " *" + tls_name + ";\n";
      hoisted += "static inline void " + restore_name + "(" + env_type + " *const *prev) {\n";
      hoisted += "  " + tls_name + " = *prev;\n";
      hoisted += "}\n";
      hoisted += "static " + c.result + " " + fn_name + "(" + param_list + ") {\n";
      hoisted += "  " + env_type + " *__recast_env = " + tls_name + ";\n";
      hoisted += "  (void)__recast_env;\n";
      hoisted += replace_captures(c.body, capture_map) + "\n}\n";

      local_setup = env_type + " " + env_inst + " = { " + init_list + " };\n";
      local_setup += env_type + " *" + prev_name + " __attribute__((cleanup(" + restore_name + "))) = " + tls_name + ";\n";
      local_setup += tls_name + " = &" + env_inst;
    }

    edits.push_back({func.begin, func.begin, hoisted});
    edits.push_back({c.begin, c.end, local_setup});
    collect_identifier_edits(source, c, closures, fn_name, edits);
  }

  // 2. Lower direct-only closures at declaration sites.
  for (const auto &c : closures) {
    if (c.used_as_value) continue;
    std::string declarations;
    for (const auto &capture : c.captures) {
      const auto storage = "__recast_" + c.name + "_" + capture.name;
      if (capture.reference) {
        declarations += "__typeof__(&" + capture.name + ") " + storage + " = &" + capture.name + ";\n";
      } else {
        declarations += "__typeof__(" + capture.name + ") " + storage + " = " + capture.name + ";\n";
      }
    }
    edits.push_back({c.begin, c.end, declarations});
  }

  std::stable_sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) {
    if (a.begin != b.begin) return a.begin > b.begin;
    return a.end > b.end;
  });

  std::string output = source;
  for (const auto &e : edits) {
    output.replace(e.begin, e.end - e.begin, e.text);
  }

  // 3. Inline direct-only closure calls (function-pointer closure references
  //    were scoped and queued as edits in step 1).
  for (const auto &closure : closures) {
    if (closure.used_as_value) continue;

    std::map<std::string, std::string> names;
    for (const auto &capture : closure.captures) {
      const auto storage = "__recast_" + closure.name + "_" + capture.name;
      names.emplace(capture.name, capture.reference ? "(*" + storage + ")" : storage);
    }
    const auto body = replace_captures(closure.body, names);
    std::size_t pos = 0;
    while ((pos = output.find(closure.name, pos)) != std::string::npos) {
      const auto after_name = pos + closure.name.size();
      const auto open = output.find_first_not_of(" \t\r\n", after_name);
      if ((pos && is_identifier_byte(static_cast<unsigned char>(output[pos - 1]))) ||
          open == std::string::npos || output[open] != '(' || in_directive(output, pos)) {
        pos = after_name;
        continue;
      }
      if (brace_depth_before(output, pos) == 0)
        throw std::runtime_error("Recast closure calls are supported only inside function bodies");
      const auto close = matching(output, open, '(', ')');
      auto call_parts = comma_parts(std::string_view(output).substr(open + 1, close - open - 1));
      std::string expression = "({ ";
      if (!closure.parameters.empty() && closure.parameters != "void") {
        const auto declarations = comma_parts(closure.parameters);
        if (declarations.size() != call_parts.size())
          throw std::runtime_error("Recast closure call argument count does not match its parameters");
        for (std::size_t i = 0; i < declarations.size(); ++i) {
          auto declaration = trim(declarations[i]);
          const auto end = declaration.find_last_not_of(" \t\r\n*");
          std::size_t begin = end;
          while (begin && (std::isalnum(static_cast<unsigned char>(declaration[begin - 1])) || declaration[begin - 1] == '_')) --begin;
          if (end == std::string::npos ||
              (!std::isalnum(static_cast<unsigned char>(declaration[end])) && declaration[end] != '_'))
            throw std::runtime_error("Recast closure parameters require names");
          expression += declaration + " = " + trim(call_parts[i]) + "; ";
        }
      } else if (!call_parts.empty() && !trim(call_parts[0]).empty()) {
        throw std::runtime_error("Recast void closure takes no arguments");
      }
      auto lowered_body = body;
      std::string result_expression;
      const auto return_pos = lowered_body.rfind("return");
      if (return_pos != std::string::npos) {
        const auto semicolon = lowered_body.find(';', return_pos);
        if (semicolon == std::string::npos)
          throw std::runtime_error("Recast closure return must end with a semicolon");
        auto value = trim(lowered_body.substr(return_pos + 6, semicolon - return_pos - 1));
        if (value.empty())
          lowered_body.replace(return_pos, semicolon - return_pos + 1, "(void)0;");
        else {
          result_expression = "__recast_result_" + closure.name;
          lowered_body.replace(return_pos, semicolon - return_pos + 1, result_expression + " = " + value + ";");
        }
      }
      if (!result_expression.empty())
        expression += closure.result + " " + result_expression + " = (" + closure.result + "){0}; ";
      expression += lowered_body;
      if (!result_expression.empty()) expression += " " + result_expression + ";";
      expression += " })";
      output.replace(pos, close - pos + 1, expression);
      pos += expression.size();
    }
  }
  return output;
}

} // namespace defer_tool
