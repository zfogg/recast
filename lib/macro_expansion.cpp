#include "clang_tokens.h"
#include "transform.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace defer_tool {
using namespace detail;

std::string expand_wrappers(CXTranslationUnit unit, const std::string &path, const std::string &source,
                            WrapperKind kind, bool allow_other_files) {
  // Index all visible definitions: a wrapper can reach a marker through other
  // macros, including definitions from headers and conditional redefinitions.
  std::map<std::string, std::vector<CXCursor>> definitions;
  auto root = children(clang_getTranslationUnitCursor(unit));
  for (auto cursor : root)
    if (clang_getCursorKind(cursor) == CXCursor_MacroDefinition)
      definitions[spelling(cursor)].push_back(cursor);
  const std::set<std::string> defer_markers = {"defer", "defer_named", "defer_cancel"};
  const std::set<std::string> closure_markers = {"closure", "recast_closure"};
  const auto &markers = kind == WrapperKind::defer ? defer_markers : closure_markers;
  const std::string wrapper = kind == WrapperKind::defer ? "defer wrapper" : "closure wrapper";
  using Dependency = std::pair<WrapperKind, std::string>;
  std::map<Dependency, bool> memo;
  std::set<Dependency> visiting;
  // Cycles are not memoized as negative results: a different path through the
  // same cycle may still reach a defer marker.
  std::function<std::pair<bool, bool>(const std::string &, WrapperKind)> reaches =
      [&](const std::string &name, WrapperKind target) -> std::pair<bool, bool> {
    const auto &target_markers = target == WrapperKind::defer ? defer_markers : closure_markers;
    if (target_markers.count(name))
      return {true, false};
    const Dependency key{target, name};
    if (const auto cached = memo.find(key); cached != memo.end())
      return {cached->second, false};
    const auto it = definitions.find(name);
    if (it == definitions.end())
      return {false, false};
    if (visiting.size() >= 128)
      throw std::runtime_error(wrapper + " dependency nesting exceeds the supported limit");
    if (!visiting.insert(key).second)
      return {false, true};
    bool result = false, cyclic = false;
    for (auto definition : it->second) {
      const auto parts = tokens(unit, clang_getCursorExtent(definition));
      for (std::size_t i = 1; i < parts.size() && !result; ++i)
        if (parts[i].kind == CXToken_Identifier && parts[i].text != name) {
          const auto dependency = reaches(parts[i].text, target);
          result = dependency.first;
          cyclic = cyclic || dependency.second;
        }
    }
    visiting.erase(key);
    if (result || !cyclic)
      memo[key] = result;
    return {result, cyclic};
  };
  std::vector<Edit> edits;
  const auto canonical = std::filesystem::weakly_canonical(std::filesystem::absolute(std::filesystem::path(path)));
  // Only expand invocations whose definition or arguments can contain a marker;
  // unrelated macros retain the preprocessor's ordinary behavior.
  for (auto cursor : root) {
    if (clang_getCursorKind(cursor) != CXCursor_MacroExpansion || markers.count(spelling(cursor)))
      continue;
    CXFile file = nullptr;
    clang_getExpansionLocation(clang_getCursorLocation(cursor), &file, nullptr, nullptr, nullptr);
    if (!file)
      continue;
    const auto invocation = tokens(unit, clang_getCursorExtent(cursor));
    bool relevant = reaches(spelling(cursor), kind).first;
    for (const auto &token : invocation)
      if (token.kind == CXToken_Identifier && markers.count(token.text))
        relevant = true;
    if (!relevant)
      continue;
    unsigned line = 0, column = 0;
    clang_getExpansionLocation(clang_getCursorLocation(cursor), nullptr, &line, &column, nullptr);
    const auto wrapper_error = [&](const std::string &message) {
      return std::runtime_error(consume_string(clang_getFileName(file)) + ":" + std::to_string(line) + ":" +
                                std::to_string(column) + ": " + message);
    };
    if (std::filesystem::weakly_canonical(
            std::filesystem::absolute(std::filesystem::path(consume_string(clang_getFileName(file))))) != canonical) {
      if (allow_other_files)
        continue;
      throw wrapper_error(wrapper + " in included files is not supported; move the function into a C source file");
    }
    const auto first = begin(cursor), last = end(cursor);
    const auto original = std::string_view(source).substr(first, last - first);
    const auto newlines = std::count(original.begin(), original.end(), '\n');
    for (std::size_t i = 1; i < invocation.size(); ++i) {
      const auto &token = invocation[i];
      if (token.kind == CXToken_Identifier && definitions.count(token.text) && !reaches(token.text, kind).first &&
          !(kind == WrapperKind::closure && reaches(token.text, WrapperKind::defer).first))
        throw wrapper_error(wrapper + " arguments containing macros cannot be expanded safely; use a local value");
      if (token.text == "__COUNTER__")
        throw wrapper_error(wrapper + " arguments containing __COUNTER__ cannot be expanded safely");
      if (newlines && token.text == "__LINE__")
        throw wrapper_error(wrapper + " arguments containing __LINE__ must be on one line; use a local value");
    }
    const auto definition = clang_getCursorReferenced(cursor);
    if (clang_Cursor_isNull(definition))
      throw wrapper_error("cannot resolve " + wrapper + ": " + spelling(cursor));
    const auto parts = tokens(unit, clang_getCursorExtent(definition));
    if (parts.empty())
      throw wrapper_error("cannot read " + wrapper + ": " + spelling(cursor));
    const bool function = clang_Cursor_isMacroFunctionLike(definition);
    // Restrict expansion to parameter substitution that can be reconstructed
    // without changing preprocessing semantics; reject ambiguous constructs.
    std::size_t body = 1;
    std::vector<std::string> parameters;
    bool variadic = false;
    if (function) {
      if (parts.size() < 3 || parts[1].text != "(")
        throw wrapper_error("cannot parse " + wrapper + " parameters");
      body = 2;
      while (body < parts.size() && parts[body].text != ")") {
        if (parts[body].text != ",") {
          if (parts[body].text == "..." && body + 1 < parts.size() && parts[body + 1].text == ")") {
            variadic = true;
            parameters.push_back("__VA_ARGS__");
          } else {
            if (parts[body].kind != CXToken_Identifier)
              throw wrapper_error("complex " + wrapper + " parameters are unsupported");
            parameters.push_back(parts[body].text);
          }
        }
        ++body;
      }
      if (body == parts.size())
        throw wrapper_error("unterminated " + wrapper + " parameters");
      ++body;
    }
    if (std::any_of(parts.begin() + static_cast<std::ptrdiff_t>(body), parts.end(), [](const Token &part) {
          return part.text == "#" || part.text == "##" || part.text == "__VA_OPT__" || part.text == "_Pragma" ||
                 part.text == "__COUNTER__";
        }))
      throw wrapper_error(wrapper + " uses unsupported stringification, token pasting, __VA_OPT__, _Pragma, or __COUNTER__");
    std::vector<std::string> arguments;
    if (function) {
      if (invocation.size() < 3 || invocation[1].text != "(")
        throw wrapper_error("cannot parse " + wrapper + " invocation");
      unsigned argument_start = invocation[1].finish;
      std::size_t first_argument_token = 2;
      const auto argument = [&](std::size_t end_index) {
        if (!newlines)
          return trim(source.substr(argument_start, invocation[end_index].start - argument_start));
        // Clang expands arguments as tokens. Flatten layout and comments so a
        // duplicated argument cannot introduce extra physical lines.
        std::string value;
        for (std::size_t i = first_argument_token; i < end_index; ++i) {
          const auto &token = invocation[i];
          if (token.kind == CXToken_Comment)
            continue;
          if (token.text == "#" || token.text.find('\n') != std::string::npos)
            throw wrapper_error(wrapper + " cannot safely substitute a line-spliced token or directive");
          if (!value.empty())
            value += ' ';
          value += token.text;
        }
        return value;
      };
      // Commas nested in parentheses, brackets, or braces belong to an argument.
      int depth = 0;
      for (std::size_t i = 2; i < invocation.size(); ++i) {
        const auto &token = invocation[i];
        if (token.text == ")" && depth == 0) {
          const auto value = argument(i);
          if (!value.empty() || !parameters.empty())
            arguments.push_back(value);
          break;
        }
        if (token.text == "," && depth == 0) {
          arguments.push_back(argument(i));
          argument_start = token.finish;
          first_argument_token = i + 1;
        } else if (token.text == "(" || token.text == "[" || token.text == "{")
          ++depth;
        else if (token.text == ")" || token.text == "]" || token.text == "}")
          --depth;
      }
      const auto fixed = parameters.size() - (variadic ? 1U : 0U);
      if ((!variadic && arguments.size() != parameters.size()) || (variadic && arguments.size() < fixed))
        throw wrapper_error(wrapper + " argument count does not match its definition");
      if (variadic) {
        std::string remaining;
        for (std::size_t i = fixed; i < arguments.size(); ++i) {
          if (i > fixed)
            remaining += ", ";
          remaining += arguments[i];
        }
        arguments.resize(fixed);
        arguments.push_back(std::move(remaining));
      }
    }
    std::string replacement;
    for (std::size_t i = body; i < parts.size(); ++i) {
      if (parts[i].kind == CXToken_Comment)
        continue;
      const auto param = std::find(parameters.begin(), parameters.end(), parts[i].text);
      if (!replacement.empty())
        replacement += ' ';
      replacement +=
          param == parameters.end() ? parts[i].text : arguments[static_cast<std::size_t>(param - parameters.begin())];
    }
    replacement.append(static_cast<std::size_t>(newlines), '\n');
    edits.push_back({first, last, std::move(replacement)});
  }
  std::sort(edits.begin(), edits.end(),
            [](const Edit &a, const Edit &b) { return a.start != b.start ? a.start < b.start : a.finish > b.finish; });
  // Expand only the outermost invocation in this pass. A later pass handles
  // nested wrappers after their enclosing macro has been substituted.
  std::vector<Edit> outermost;
  for (const auto &edit : edits) {
    if (!outermost.empty() && edit.start < outermost.back().finish) {
      if (edit.finish > outermost.back().finish)
        throw std::runtime_error("overlapping " + wrapper + " expansions cannot be transformed safely");
      continue;
    }
    outermost.push_back(edit);
  }
  auto result = source;
  for (auto edit = outermost.rbegin(); edit != outermost.rend(); ++edit)
    result.replace(edit->start, edit->finish - edit->start, edit->replacement);
  return result;
}

} // namespace defer_tool
