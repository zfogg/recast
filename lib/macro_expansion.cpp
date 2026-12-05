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

namespace {
enum class DependencyKind { defer, closure, stateful, line };

struct ArgumentProbe {
  std::string id;
  std::string input;

  std::string placeholder() const { return "\x1f" + id + "\x1f"; }
};

struct WrapperEdit : Edit {
  std::vector<ArgumentProbe> probes;
};
} // namespace

std::string expand_wrappers(CXTranslationUnit unit, const std::string &path, const std::string &source,
                            WrapperKind kind, bool allow_other_files, const WrapperProbe &probe) {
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
  const auto target = kind == WrapperKind::defer ? DependencyKind::defer : DependencyKind::closure;
  const std::string wrapper = kind == WrapperKind::defer ? "defer wrapper" : "closure wrapper";
  using Dependency = std::pair<DependencyKind, std::string>;
  std::map<Dependency, bool> memo;
  std::set<Dependency> visiting;
  // Cycles are not memoized as negative results: a different path through the
  // same cycle may still reach a defer marker.
  std::function<std::pair<bool, bool>(const std::string &, DependencyKind)> reaches =
      [&](const std::string &name, DependencyKind dependency_kind) -> std::pair<bool, bool> {
    if ((dependency_kind == DependencyKind::defer && defer_markers.count(name)) ||
        (dependency_kind == DependencyKind::closure && closure_markers.count(name)) ||
        (dependency_kind == DependencyKind::line && name == "__LINE__") ||
        (dependency_kind == DependencyKind::stateful &&
         (name == "__COUNTER__" || name == "_Pragma" || name == "__pragma")))
      return {true, false};
    const Dependency key{dependency_kind, name};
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
      const bool function_like = clang_Cursor_isMacroFunctionLike(definition);
      std::size_t start = 1;
      std::set<std::string> parameters;
      if (function_like) {
        // Parameter names are placeholders, not references to other macros.
        for (; start < parts.size() && parts[start].text != ")"; ++start) {
          if (parts[start].kind == CXToken_Identifier)
            parameters.insert(parts[start].text);
        }
        if (start < parts.size())
          ++start;
      }
      for (std::size_t i = start; i < parts.size() && !result; ++i)
        if ((parts[i].kind == CXToken_Identifier || parts[i].kind == CXToken_Keyword) &&
            !parameters.count(parts[i].text) &&
            (parts[i].text != name || dependency_kind == DependencyKind::stateful)) {
          const auto dependency = reaches(parts[i].text, dependency_kind);
          result = dependency.first;
          cyclic = cyclic || dependency.second;
        }
    }
    visiting.erase(key);
    if (!cyclic)
      memo[key] = result;
    return {result, cyclic};
  };
  std::vector<WrapperEdit> edits;
  std::size_t next_probe = 0;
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
    bool relevant = reaches(spelling(cursor), target).first;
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
      if (token.text == "__COUNTER__" || token.text == "_Pragma" || token.text == "__pragma")
        throw wrapper_error(wrapper + " arguments containing __COUNTER__ or a pragma cannot be expanded safely");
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
    std::vector<ArgumentProbe> probes;
    if (function) {
      if (invocation.size() < 3 || invocation[1].text != "(")
        throw wrapper_error("cannot parse " + wrapper + " invocation");
      unsigned argument_start = invocation[1].finish;
      std::size_t first_argument_token = 2;
      const auto argument = [&](std::size_t end_index) -> std::string {
        bool ordinary = false;
        bool recast = false;
        for (std::size_t i = first_argument_token; i < end_index; ++i) {
          const auto &token = invocation[i];
          if (token.kind != CXToken_Identifier)
            continue;
          if (reaches(token.text, target).first ||
              (kind == WrapperKind::closure && reaches(token.text, DependencyKind::defer).first)) {
            recast = true;
          } else if (definitions.count(token.text)) {
            const auto [stateful, recursive] = reaches(token.text, DependencyKind::stateful);
            if (stateful || recursive)
              throw wrapper_error(wrapper + " cannot pre-expand a recursive argument macro or one that uses __COUNTER__ or a pragma");
            if (newlines && reaches(token.text, DependencyKind::line).first)
              throw wrapper_error(wrapper + " argument macro uses __LINE__ in a multiline call; use a local value");
            ordinary = true;
          }
        }
        if (ordinary && recast)
          throw wrapper_error(wrapper + " cannot pre-expand an argument that mixes ordinary macros and Recast markers");
        if (!newlines && !ordinary)
          return trim(source.substr(argument_start, invocation[end_index].start - argument_start));
        // Preserve token adjacency for stringification, while normalizing
        // whitespace and comments so duplicated arguments stay on one line.
        std::string value;
        unsigned previous = argument_start;
        for (std::size_t i = first_argument_token; i < end_index; ++i) {
          const auto &token = invocation[i];
          if (token.kind == CXToken_Comment) {
            if (!value.empty() && value.back() != ' ')
              value += ' ';
            previous = token.finish;
            continue;
          }
          if (token.text == "#" || token.text.find('\n') != std::string::npos)
            throw wrapper_error(wrapper + " cannot safely substitute a line-spliced token or directive");
          if (!value.empty() && previous < token.start && value.back() != ' ') {
            auto gap = std::string_view(source).substr(previous, token.start - previous);
            while (gap.starts_with("\\\n") || gap.starts_with("\\\r\n"))
              gap.remove_prefix(gap[1] == '\r' ? 3 : 2);
            if (!gap.empty())
              value += ' ';
          }
          value += token.text;
          previous = token.finish;
        }
        if (ordinary) {
          probes.push_back({"__recast_macro_argument_" + std::to_string(next_probe++) + ":", std::move(value)});
          return probes.back().placeholder();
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
    edits.push_back({{first, last, std::move(replacement)}, std::move(probes)});
  }
  std::sort(edits.begin(), edits.end(),
            [](const WrapperEdit &a, const WrapperEdit &b) {
              return a.start != b.start ? a.start < b.start : a.finish > b.finish;
            });
  // Expand only the outermost invocation in this pass. A later pass handles
  // nested wrappers after their enclosing macro has been substituted.
  std::vector<WrapperEdit> outermost;
  for (auto &edit : edits) {
    if (!outermost.empty() && edit.start < outermost.back().finish) {
      if (edit.finish > outermost.back().finish)
        throw std::runtime_error("overlapping " + wrapper + " expansions cannot be transformed safely");
      continue;
    }
    outermost.push_back(std::move(edit));
  }
  if (std::any_of(outermost.begin(), outermost.end(), [](const auto &edit) { return !edit.probes.empty(); })) {
    if (!probe)
      throw std::runtime_error(wrapper + " cannot pre-expand argument macros without Clang probe context");
    auto scratch = source;
    for (auto edit = outermost.rbegin(); edit != outermost.rend(); ++edit) {
      std::string reports;
      for (const auto &request : edit->probes)
        reports += "__recast_report_macro_argument(\"" + request.id + "\", " + request.input + ") ";
      scratch.insert(edit->start, reports);
    }
    const auto messages = probe(scratch);
    for (auto &edit : outermost)
      for (const auto &request : edit.probes) {
        const auto message = std::find_if(messages.begin(), messages.end(), [&](const std::string &text) {
          return text.starts_with(request.id);
        });
        if (message == messages.end())
          throw std::runtime_error(path + ": Clang could not pre-expand " + wrapper + " argument: " + request.input);
        const auto expanded = message->substr(request.id.size());
        const auto placeholder = request.placeholder();
        for (auto position = edit.replacement.find(placeholder); position != std::string::npos;
             position = edit.replacement.find(placeholder, position + expanded.size()))
          edit.replacement.replace(position, placeholder.size(), expanded);
      }
  }
  auto result = source;
  for (auto edit = outermost.rbegin(); edit != outermost.rend(); ++edit)
    result.replace(edit->start, edit->finish - edit->start, edit->replacement);
  return result;
}

} // namespace defer_tool
