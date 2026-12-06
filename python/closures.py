"""Lower borrowed closure markers into local C statement expressions."""

from __future__ import annotations

import ctypes
import re
from dataclasses import dataclass
from pathlib import Path

from clang import cindex

CLOSURE_MARKERS = {"closure", "recast_closure"}
PAIRS = {"(": ")", "[": "]", "{": "}"}
DIRECTIVE = re.compile(rb"(?m)^[ \t]*\#(?:\\\r?\n|\\[^\r\n]|[^\\\r\n])*")


class ClosureError(ValueError):
    """A closure does not satisfy the borrowed closure contract."""


class SourceRangeList(ctypes.Structure):
    _fields_ = [("count", ctypes.c_uint), ("ranges", ctypes.POINTER(cindex.SourceRange))]


def skipped_ranges(tu: cindex.TranslationUnit, file: cindex.File) -> list[tuple[int, int]]:
    """Use the same active preprocessor branches as the compiler."""
    get_ranges = cindex.conf.lib.clang_getSkippedRanges
    get_ranges.argtypes = [cindex.c_object_p, cindex.c_object_p]
    get_ranges.restype = ctypes.POINTER(SourceRangeList)
    dispose = cindex.conf.lib.clang_disposeSourceRangeList
    dispose.argtypes = [ctypes.POINTER(SourceRangeList)]
    dispose.restype = None
    ranges = get_ranges(tu.obj, file.obj)
    if not ranges:
        return []
    try:
        return [
            (extent.start.offset, extent.end.offset)
            for extent in ranges.contents.ranges[:ranges.contents.count]
        ]
    finally:
        dispose(ranges)


@dataclass
class Closure:
    result: str
    parameters: list[list[str]]
    captures: dict[str, str]
    body: list[str]
    storage: str

    def lower_call(self, arguments: list[list[str]]) -> str:
        if len(arguments) != len(self.parameters):
            raise ClosureError("Recast closure call argument count does not match its parameters")
        code = ["({"]
        for parameter, argument in zip(self.parameters, arguments, strict=True):
            code.extend((*parameter, "=", " ".join(argument), ";"))

        body = [
            self.captures.get(token, token) if offset == 0 or self.body[offset - 1] not in {".", "->"} else token
            for offset, token in enumerate(self.body)
        ]
        result_slot = f"{self.storage}_result"
        if self.result != "void":
            code.extend((self.result, result_slot, ";"))
        # Keep cleanup inside an inner block so it runs after saving the
        # result and before the statement expression yields that result.
        code.append("{")
        if "return" in body:
            position = body.index("return")
            if body[-1] != ";" or any(token in {"return", ";"} for token in body[position + 1:-1]):
                raise ClosureError("Recast closure requires a single final return")
            code.extend(body[:position])
            if self.result == "void" and body[position + 1:-1]:
                raise ClosureError("Recast void closure cannot return a value")
            if self.result != "void":
                if not body[position + 1:-1]:
                    raise ClosureError("Recast closure requires a return value")
                code.extend((result_slot, "=", *body[position + 1:]))
        elif self.result == "void":
            code.extend(body)
        else:
            raise ClosureError("Recast closure requires a return value")
        result_expression = "(void)0" if self.result == "void" else result_slot
        return " ".join((*code, "}", result_expression, "; })"))


def split_arguments(tokens: list[str], start: int) -> tuple[list[list[str]], int]:
    """Split at top-level commas and return the index after the closing token."""
    closer = PAIRS[tokens[start]]
    groups: list[list[str]] = []
    part = start + 1
    stack: list[str] = []
    for position in range(part, len(tokens)):
        token = tokens[position]
        if not stack and token == closer:
            if position != part or groups:
                groups.append(tokens[part:position])
            return groups, position + 1
        if not stack and token == "," and closer == ")":
            groups.append(tokens[part:position])
            part = position + 1
        elif token in PAIRS:
            stack.append(PAIRS[token])
        elif token in PAIRS.values() and (not stack or stack.pop() != token):
            break
    raise ClosureError("unbalanced Recast closure expression")


def lower_closures(path: Path, source: bytes, tu: cindex.TranslationUnit) -> bytes:
    """Rewrite closure declarations and direct calls in one physical file."""
    if b"closure" not in source:
        return source
    file = tu.get_file(str(path))
    cursor = tu.cursor
    if file is None or cursor is None:
        return source
    extent = cindex.SourceRange.from_locations(
        cindex.SourceLocation.from_offset(tu, file, 0),
        cindex.SourceLocation.from_offset(tu, file, len(source)),
    )
    directives = [match.span() for match in DIRECTIVE.finditer(source)]
    ignored = iter(sorted(skipped_ranges(tu, file) + directives))
    current = next(ignored, None)
    active_macros = {
        node.location.offset
        for node in cursor.get_children()
        if (node.kind == cindex.CursorKind.MACRO_INSTANTIATION and node.spelling == "closure"
            and node.location.file and Path(node.location.file.name).resolve() == path.resolve())
    }
    tokens: list[cindex.Token] = []
    for token in tu.get_tokens(extent=extent):
        offset = token.extent.start.offset
        while current is not None and current[1] <= offset:
            current = next(ignored, None)
        if token.kind == cindex.TokenKind.COMMENT:
            continue
        if current is None or offset < current[0]:
            tokens.append(token)
    spellings = [token.spelling for token in tokens]
    scopes: list[dict[str, Closure]] = [{}]
    edits: list[tuple[int, int, bytes]] = []
    position = 0

    def replace(first: int, end: int, replacement: str) -> None:
        begin = tokens[first].extent.start.offset
        finish = tokens[end - 1].extent.end.offset
        if any(first < finish and last > begin for first, last in directives):
            raise ClosureError("preprocessor directives inside a closure cannot be moved safely")
        text = replacement.encode()
        text += b"\n" * (source[begin:finish].count(b"\n") - text.count(b"\n"))
        edits.append((begin, finish, text))

    while position < len(tokens):
        name = spellings[position]
        follows_call = spellings[position + 1:position + 2] == ["("]
        marker = name == "recast_closure" or (name == "closure" and tokens[position].extent.start.offset in active_macros)
        if marker and follows_call:
            groups, end = split_arguments(spellings, position + 1)
            if len(groups) != 5 or len(groups[0]) != 1 or not groups[0][0].isidentifier():
                raise ClosureError("expected closure(name, result_type, parameters, captures, body)")
            identifier, = groups[0]
            if len(scopes) == 1 or identifier in scopes[-1]:
                raise ClosureError("Recast closures require a unique local name")
            result = " ".join(groups[1])
            for group, pair in zip(groups[2:], ("()", "()", "{}"), strict=True):
                if group[:1] != [pair[0]] or group[-1:] != [pair[1]]:
                    raise ClosureError("malformed Recast closure parameter, capture, or body list")
            parameters, _ = split_arguments(groups[2], 0)
            if parameters == [["void"]]:
                parameters = []
            if any(len(parameter) < 2 or not parameter[-1].isidentifier() for parameter in parameters):
                raise ClosureError("Recast closure parameters require names")
            captures, _ = split_arguments(groups[3], 0)
            capture_names: dict[str, str] = {}
            storage = f"__recast_{identifier}_{tokens[position].extent.start.offset}"
            declarations = []
            for capture in captures:
                if (len(capture) != 4 or capture[0] not in {"copy", "ref"} or capture[1] != "("
                        or capture[3] != ")" or not capture[2].isidentifier()):
                    raise ClosureError("Recast closure captures must use copy(name) or ref(name)")
                variable = capture[2]
                if variable in capture_names:
                    raise ClosureError("duplicate Recast closure capture")
                slot = f"{storage}_{variable}"
                value = f"&{variable}" if capture[0] == "ref" else variable
                declarations.append(f"__typeof__({value}) {slot} = {value};")
                capture_names[variable] = f"(*{slot})" if capture[0] == "ref" else slot
            scopes[-1][identifier] = Closure(result, parameters, capture_names, groups[4][1:-1], storage)
            replace(position, end, " ".join(declarations))
            position = end
            continue
        if follows_call and (position == 0 or spellings[position - 1] not in {".", "->"}):
            closure = next((scope[name] for scope in reversed(scopes) if name in scope), None)
            if closure is not None:
                arguments, end = split_arguments(spellings, position + 1)
                replace(position, end, closure.lower_call(arguments))
                position = end
                continue
        if name == "{":
            scopes.append({})
        elif name == "}" and len(scopes) > 1:
            scopes.pop()
        position += 1

    for first, last, code in reversed(edits):
        source = source[:first] + code + source[last:]
    return source
