# fhx-parser

Fast streaming parser for Emerson DeltaV FHX configuration exports.

`fhx_parser` reads an FHX file one top-level object at a time (a `MODULE_CLASS`, a `MODULE`, an `ENUMERATION_SET`, ...) and hands each one back as a plain Python `dict`. Memory use stays flat however large the export is, and every object can go straight into `json.dumps`.

```sh
pip install fhx-parser
```

Prebuilt wheels are available for Windows and Linux (x86-64), for CPython 3.10 and later. UTF-16 exports (with a byte-order mark, as DeltaV writes them) and UTF-8 exports are both detected automatically.

## Quick start

```python
import json
import fhx_parser

for obj in fhx_parser.parse_file("export.fhx"):
    print(obj.fhxtype, obj.get("@NAME") or obj.get("@TAG"))
```

`parse_file` accepts a `str` or `pathlib.Path`. To parse text you already have in memory, use `parse_string`, which accepts a `str` or `bytes`.

## How FHX becomes a dict

| FHX | Python |
|---|---|
| Header attribute, before `{`: `NAME="PID_LOOP"` | key `"@NAME"` |
| Body field, inside `{ }`: `DESCRIPTION="..."` | key `"DESCRIPTION"` |
| Child object: `FUNCTION_BLOCK ... { }` | key `"FUNCTION_BLOCK"`, a **list** of all children of that type, in file order |
| Type of a top-level object | key `"__fhxtype"` |

Every value is a string, exactly as written in the file. Quoted strings have their quotes removed. A value written in braces, such as `RECTANGLE= { ... }`, is kept as raw text, braces included. Comments outside such braced values are dropped.

## Example: a module class

Input:

```
/* Version: 14.3.1.7230.xr */
MODULE_CLASS NAME="PID_LOOP" CATEGORY="Library/ControlModules"
 user="ADMIN" time=1700000000/* "14-Nov-2023 22:13:20" */
{
  DESCRIPTION="Single PID loop"
  PERIOD=1
  FUNCTION_BLOCK NAME="AI1" DEFINITION="AI"
  {
    DESCRIPTION="Analog input"
    ID=1001
    RECTANGLE= { X=50 Y=100 H=56 W=140 }
  }
  FUNCTION_BLOCK NAME="PID1" DEFINITION="PID"
  {
    DESCRIPTION="PID"
    ID=1002
    RECTANGLE= { X=250 Y=100 H=56 W=140 }
  }
  ATTRIBUTE_INSTANCE NAME="PID1/GAIN"
  {
    VALUE { CV=1.5 }
  }
}
```

```python
obj = next(fhx_parser.parse_file("pid_loop.fhx"))
print(json.dumps(obj, indent=2))
```

Output:

```json
{
  "@NAME": "PID_LOOP",
  "@CATEGORY": "Library/ControlModules",
  "@user": "ADMIN",
  "@time": "1700000000",
  "DESCRIPTION": "Single PID loop",
  "PERIOD": "1",
  "FUNCTION_BLOCK": [
    {
      "@NAME": "AI1",
      "@DEFINITION": "AI",
      "DESCRIPTION": "Analog input",
      "ID": "1001",
      "RECTANGLE": "{ X=50 Y=100 H=56 W=140 }"
    },
    {
      "@NAME": "PID1",
      "@DEFINITION": "PID",
      "DESCRIPTION": "PID",
      "ID": "1002",
      "RECTANGLE": "{ X=250 Y=100 H=56 W=140 }"
    }
  ],
  "ATTRIBUTE_INSTANCE": [
    {
      "@NAME": "PID1/GAIN",
      "VALUE": [
        {
          "CV": "1.5"
        }
      ]
    }
  ],
  "__fhxtype": "MODULE_CLASS"
}
```

Children are always lists, even when there is only one, so access looks the same everywhere:

```python
gain = obj["ATTRIBUTE_INSTANCE"][0]["VALUE"][0]["CV"]     # "1.5"
blocks = [fb["@NAME"] for fb in obj.get("FUNCTION_BLOCK", [])]   # ["AI1", "PID1"]
```

## Example: an enumeration set

Input:

```
ENUMERATION_SET NAME="VALVE_STATES" user="ADMIN" time=1700000000
{
  DESCRIPTION="Valve states"
  ENTRY VALUE=0 NAME="CLOSED" { }
  ENTRY VALUE=1 NAME="OPEN" { }
  ENTRY VALUE=2 NAME="TRAVEL" { }
}
```

Output of `json.dumps(obj, indent=2)`, with each entry condensed onto one line:

```json
{
  "@NAME": "VALVE_STATES",
  "@user": "ADMIN",
  "@time": "1700000000",
  "DESCRIPTION": "Valve states",
  "ENTRY": [
    { "@VALUE": "0", "@NAME": "CLOSED" },
    { "@VALUE": "1", "@NAME": "OPEN" },
    { "@VALUE": "2", "@NAME": "TRAVEL" }
  ],
  "__fhxtype": "ENUMERATION_SET"
}
```

```python
states = {e["@VALUE"]: e["@NAME"] for e in obj["ENTRY"]}
# {'0': 'CLOSED', '1': 'OPEN', '2': 'TRAVEL'}
```

## Example: a whole export as JSON Lines

Each top-level object becomes one line:

```python
with open("export.jsonl", "w", encoding="utf-8") as out:
    for obj in fhx_parser.parse_file("export.fhx"):
        out.write(json.dumps(obj) + "\n")
```

Output, for an export holding the enumeration set above, a `LOCALE` and a `MODULE`:

```json
{"@NAME": "VALVE_STATES", "@user": "ADMIN", "@time": "1700000000", "DESCRIPTION": "Valve states", "ENTRY": [{"@VALUE": "0", "@NAME": "CLOSED"}, {"@VALUE": "1", "@NAME": "OPEN"}, {"@VALUE": "2", "@NAME": "TRAVEL"}], "__fhxtype": "ENUMERATION_SET"}
{"LOCALE": "English_United States.1252", "__fhxtype": "LOCALE"}
{"@TAG": "FIC-102", "DESCRIPTION": "Flow control", "__fhxtype": "MODULE"}
```

## Type, parent and position

Every object, nested ones included, also has these read-only properties. They are not dict keys, so they never appear in the JSON:

| Property | Value |
|---|---|
| `.fhxtype` | the object's type, such as `"FUNCTION_BLOCK"` |
| `.parent` | the enclosing object, or `None` for a top-level object |
| `.start` | `(line, column, offset)` where the object starts |
| `.end` | `(line, column, offset)` of its closing `}` |

Lines and columns start at 1; offsets start at 0. With the module class above:

```python
pid = obj["FUNCTION_BLOCK"][1]
pid.fhxtype            # 'FUNCTION_BLOCK'
pid.parent["@NAME"]    # 'PID_LOOP'
pid.start              # (13, 3, 334)
obj.start, obj.end     # ((2, 1, 30), (23, 1, 529))
```

`.parent` is a weak reference: once nothing else refers to the top-level object it returns `None`. Keep the top-level object alive while you walk its children.

## Broken files

Input with a missing value in the second object:

```
LOCALE { LOCALE="English_United States.1252" }
MODULE TAG="FIC-101" { DESCRIPTION= }
MODULE TAG="FIC-102" { DESCRIPTION="Flow control" }
```

By default the parser raises `FhxParseError` at the first broken object:

```python
try:
    for obj in fhx_parser.parse_file("broken.fhx"):
        print(obj.fhxtype)          # LOCALE
except fhx_parser.FhxParseError as err:
    print(err.args)
```

```
('expected a value', 'MODULE', 2, 1, 47, 2, 37, 83)
```

The error arguments are `(message, object_type, obj_line, obj_col, obj_offset, fail_line, fail_col, fail_offset)`. The first position is where the broken object starts; the second is where parsing failed.

With `skip_errors=True` the broken object is skipped and recorded, and parsing carries on:

```python
parser = fhx_parser.parse_file("broken.fhx", skip_errors=True)
print([(o.fhxtype, o.get("@TAG")) for o in parser])
print(parser.errors)
```

```
[('LOCALE', None), ('MODULE', 'FIC-102')]
[('expected a value', 'MODULE', 2, 1, 47, 2, 37, 83)]
```

Problems the parser can work around are reported in `parser.warnings` instead, without stopping:

```python
parser = fhx_parser.parse_string('MODULE TAG="X" { ORPHAN }')
print(json.dumps(list(parser)))
print(parser.warnings)
```

```
[{"@TAG": "X", "ORPHAN": "", "__fhxtype": "MODULE"}]
["body item 'ORPHAN' has no value or body (line 1, col 25)"]
```

## Escape sequences

Strings are returned as written by default. Pass `unescape=True` to turn `\n`, `\r`, `\t` and `\\` into the characters they stand for, which is useful for expressions and multi-line descriptions:

```python
text = r'MODULE TAG="X" { EXPRESSION="IF A\nTHEN B" }'

next(fhx_parser.parse_string(text))["EXPRESSION"]
# 'IF A\\nTHEN B'

next(fhx_parser.parse_string(text, unescape=True))["EXPRESSION"]
# 'IF A\nTHEN B'
```

## API summary

| Call | Returns |
|---|---|
| `parse_file(path, unescape=False, skip_errors=False)` | iterator of top-level objects |
| `parse_string(text, unescape=False, skip_errors=False)` | the same, from a `str` or `bytes` |
| `parser.warnings` | `list[str]`, grows while you iterate |
| `parser.errors` | `list[tuple]`, skipped objects when `skip_errors=True` |
| `fhx_parser.FhxParseError` | raised on a broken object when `skip_errors=False` |

The package includes type hints.
