import gc
import json

import pytest

import fhx_parser

SAMPLE = (
    "/* header comment */\n"
    'MODULE TAG="M1" {\n'
    "  X=1\n"
    '  DESC="say ""hi"""\n'
    '  FB NAME="A" { V={ 1 2 } }\n'
    '  FB NAME="B" { }\n'
    "}\n"
    "BAD { X= }\n"
    "OK { }\n"
)


def test_module_surface():
    assert fhx_parser.BUFFER_SIZE > 0
    assert issubclass(fhx_parser.FhxObject, dict)
    assert issubclass(fhx_parser.FhxParseError, Exception)


def test_object_mapping():
    parser = fhx_parser.parse_string(SAMPLE, skip_errors=True)
    module, ok = list(parser)

    assert module.fhxtype == "MODULE"
    assert module["__fhxtype"] == "MODULE"
    assert module["@TAG"] == "M1"
    assert module["X"] == "1"
    assert module["DESC"] == 'say "hi"'
    assert [fb["@NAME"] for fb in module["FB"]] == ["A", "B"]
    assert module["FB"][0]["V"] == "{ 1 2 }"
    assert ok.fhxtype == "OK"
    json.dumps(module)


def test_positions_and_parent():
    module = next(fhx_parser.parse_string(SAMPLE))
    assert module.start == (2, 1, 21)
    assert module.end[0] == 7
    assert module.parent is None

    child = module["FB"][0]
    assert child.parent is module
    del module
    gc.collect()
    assert child.parent is None


def test_stop_mode_raises():
    parser = fhx_parser.parse_string(SAMPLE)
    assert next(parser).fhxtype == "MODULE"
    with pytest.raises(fhx_parser.FhxParseError) as info:
        next(parser)
    args = info.value.args
    assert len(args) == 8
    assert args[1] == "BAD"
    assert args[2] == 8


def test_skip_mode_records_errors():
    parser = fhx_parser.parse_string(SAMPLE, skip_errors=True)
    assert [o.fhxtype for o in parser] == ["MODULE", "OK"]
    assert len(parser.errors) == 1
    assert parser.errors[0][1] == "BAD"


@pytest.mark.parametrize(
    "encode",
    [
        lambda s: s.encode("utf-8"),
        lambda s: b"\xef\xbb\xbf" + s.encode("utf-8"),
        lambda s: b"\xff\xfe" + s.encode("utf-16-le"),
    ],
    ids=["utf8", "utf8-bom", "utf16le-bom"],
)
def test_encodings_from_file(tmp_path, encode):
    text = 'OK NAME="caf\u00e9 \U0001f600" { }\n'
    path = tmp_path / "sample.fhx"
    path.write_bytes(encode(text))

    from_file = list(fhx_parser.parse_file(path))
    from_bytes = list(fhx_parser.parse_string(encode(text)))
    assert from_file == from_bytes
    assert from_file[0]["@NAME"] == "caf\u00e9 \U0001f600"


def test_unescape():
    raw = 'OK { S="a\\tb" }'
    assert next(fhx_parser.parse_string(raw))["S"] == "a\\tb"
    assert next(fhx_parser.parse_string(raw, unescape=True))["S"] == "a\tb"


def test_parse_string_rejects_other_types():
    with pytest.raises(TypeError):
        fhx_parser.parse_string(123)
