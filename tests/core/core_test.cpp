// Standalone check of fhx_core.hpp: no Python, nothing to link.
#include "fhx/fhx_core.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,    \
                         __LINE__, #cond);                                 \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

static const char kText[] =
    "/* header comment */\n"
    "MODULE TAG=\"M1\" {\n"
    "  X=1\n"
    "  DESC=\"say \"\"hi\"\"\"\n"
    "  FB NAME=\"A\" { V={ 1 2 } }\n"
    "}\n"
    "BAD { X= }\n"
    "OK { }\n";

static void test_stop_mode() {
    fhx::MemoryReader reader(kText, std::strlen(kText));
    fhx::Parser parser;
    parser.set_reader(&reader);

    fhx::ObjectPtr obj;
    fhx::ErrorInfo err;

    CHECK(parser.next(obj, err) == fhx::Next::Object);
    CHECK(obj->type == "MODULE");
    CHECK(obj->line == 2 && obj->col == 1);
    CHECK(obj->attributes.size() == 1);
    CHECK(obj->attributes[0].name == "TAG");
    CHECK(obj->attributes[0].value.text == "M1");
    CHECK(obj->items.size() == 3);
    CHECK(!obj->items[0].is_object && obj->items[0].field.value.text == "1");
    CHECK(obj->items[1].field.value.kind == fhx::Kind::String);
    CHECK(obj->items[1].field.value.text == "say \"hi\"");
    CHECK(obj->items[2].is_object && obj->items[2].child->type == "FB");
    const fhx::Field& v = obj->items[2].child->items[0].field;
    CHECK(v.value.kind == fhx::Kind::Compound && v.value.text == "{ 1 2 }");

    CHECK(parser.next(obj, err) == fhx::Next::Error);
    CHECK(err.object_type == "BAD");
    CHECK(err.obj_line == 7);
}

static void test_skip_mode() {
    fhx::Options opt;
    opt.skip_errors = true;
    fhx::MemoryReader reader(kText, std::strlen(kText));
    fhx::Parser parser(opt);
    parser.set_reader(&reader);

    fhx::ObjectPtr obj;
    fhx::ErrorInfo err;
    std::string types;
    while (parser.next(obj, err) == fhx::Next::Object) types += obj->type + ";";

    CHECK(types == "MODULE;OK;");
    std::vector<fhx::ErrorInfo> skipped = parser.take_skipped();
    CHECK(skipped.size() == 1);
    CHECK(!skipped.empty() && skipped[0].object_type == "BAD");
}

static void test_utf16le_bom() {
    std::string utf16 = "\xFF\xFE";
    for (char c : std::string("OK NAME=\"")) { utf16 += c; utf16 += '\0'; }
    utf16 += "\xE9";
    utf16 += '\0';
    for (char c : std::string("\" { }")) { utf16 += c; utf16 += '\0'; }

    fhx::Parser parser;
    parser.load_memory(utf16.data(), utf16.size());
    fhx::ObjectPtr obj;
    fhx::ErrorInfo err;
    CHECK(parser.next(obj, err) == fhx::Next::Object);
    CHECK(obj->attributes.size() == 1);
    CHECK(!obj->attributes.empty() && obj->attributes[0].value.text == "\xC3\xA9");
    CHECK(parser.next(obj, err) == fhx::Next::End);
}

int main() {
    test_stop_mode();
    test_skip_mode();
    test_utf16le_bom();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed (FHX_BUFFER_SIZE=%u)\n", failures,
                     (unsigned)FHX_BUFFER_SIZE);
        return 1;
    }
    std::printf("ok (FHX_BUFFER_SIZE=%u)\n", (unsigned)FHX_BUFFER_SIZE);
    return 0;
}
