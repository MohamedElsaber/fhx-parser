import os
from collections.abc import Iterator
from typing import Any, final

BUFFER_SIZE: int

Position = tuple[int, int, int]
ErrorTuple = tuple[str, str, int, int, int, int, int, int]

class FhxObject(dict[str, Any]):
    @property
    def fhxtype(self) -> str: ...
    @property
    def parent(self) -> FhxObject | None: ...
    @property
    def start(self) -> Position: ...
    @property
    def end(self) -> Position: ...

@final
class FhxParser(Iterator[FhxObject]):
    @property
    def warnings(self) -> list[str]: ...
    @property
    def errors(self) -> list[ErrorTuple]: ...
    def __iter__(self) -> FhxParser: ...
    def __next__(self) -> FhxObject: ...

class FhxParseError(Exception):
    args: ErrorTuple

def parse_file(
    path: str | bytes | os.PathLike[str] | os.PathLike[bytes],
    unescape: bool = False,
    skip_errors: bool = False,
) -> FhxParser: ...
def parse_string(
    text: str | bytes,
    unescape: bool = False,
    skip_errors: bool = False,
) -> FhxParser: ...
