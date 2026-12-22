#include "vsl/json/model_json.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"

#include <iostream>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

static Model P(const std::string& src) { return text::parse_text(src).model; }

/// Encode -> JSON text -> parse -> decode, and require the model hash to survive.
static void roundtrip(const std::string& label, const Model& m) {
    const std::string js = json::model_to_json_string(m);
    check(!js.empty(), label + ": json text produced");

    Model back;
    std::string err;
    if (!json::model_from_json_string(js, back, err)) {
        check(false, label + ": decode failed: " + err);
        return;
    }
    check(hash_model(back) == hash_model(m), label + ": model hash survives JSON roundtrip");
    check(back.structural_equals(m), label + ": structurally equal after roundtrip");

    // Re-encoding must be byte-identical (deterministic output).
    check(json::model_to_json_string(back) == js, label + ": encoding is deterministic");
}

// ---------------------------------------------------------------------------
// 1. JSON value layer
// ---------------------------------------------------------------------------
static void test_json_value() {
    json::Value v = json::Value::object();
    v.set("a", json::Value::integer(1));
    v.set("b", json::Value::string("x\"y\n"));
    v.set("c", json::Value::boolean(true));
    v.set("d", json::Value::null());
    v.set("e", json::Value::array({json::Value::integer(1), json::Value::number(2.5)}));

    const std::string text = json::dump(v);
    json::Value back;
    std::string err;
    check(json::parse(text, back, err), "dump output re-parses");
    check(back.get("a") && back.get("a")->kind == json::Value::Kind::Int && back.get("a")->i == 1,
          "int survives");
    check(back.get("b") && back.get("b")->s == "x\"y\n", "escapes round-trip");
    check(back.get("c") && back.get("c")->b, "bool survives");
    check(back.get("d") && back.get("d")->kind == json::Value::Kind::Null, "null survives");
    check(back.get("e") && back.get("e")->a.size() == 2, "array survives");
    check(back.get("e")->a[1].kind == json::Value::Kind::Float, "float survives");

    // Object key order is preserved.
    check(!back.o.empty() && back.o[0].first == "a" && back.o[1].first == "b",
          "object key order is preserved");

    // set() overwrites an existing key in place.
    v.set("a", json::Value::integer(9));
    check(v.get("a")->i == 9 && v.o.size() == 5, "set overwrites without duplicating");

    // Pretty printing re-parses too.
    json::Value pretty;
    check(json::parse(json::dump(v, 2), pretty, err), "pretty output re-parses");

    // Malformed input is rejected.
    json::Value bad;
    check(!json::parse("{", bad, err), "unterminated object rejected");
    check(!json::parse("{\"a\":1} trailing", bad, err), "trailing content rejected");
    check(!json::parse("", bad, err), "empty input rejected");
    check(!err.empty(), "parse errors report a message");
}

// ---------------------------------------------------------------------------
// 2. Model round-trips across the whole grammar surface
// ---------------------------------------------------------------------------
static void test_model_roundtrips() {
    roundtrip("minimal", P("package /p\nX : int32 = 1\n"));
    roundtrip("no package", P("X : int32 = 1\n"));
    roundtrip("headless entries", P("package /p\nRun => [<- A, <- B]\n"));
    roundtrip("duplicate names", P("package /p\nItems = [A : int32 = 1, A : int32 = 2]\n"));

    roundtrip("all value kinds", P(R"(
package /p
I : int32 = -5
F : float64 = 1.5
S : string = "hi"
B : bool = true
R : ref = Other
E : int32 = ${I}
N : float64 = .nan
P : float64 = .inf
M : float64 = .neginf
Other : int32 = 7
)"));

    roundtrip("containers and roles", P(R"(
package /p
Bag : Type { kind = .record }
Obj : Bag { a = 1, b = 2 }
Lst : [int32] = [1, 2, 3]
Par : int32 = Add(1, 2)
)"));

    roundtrip("decorators", P(R"(
package /p
#[Doc{ text = "hello" }, !0, Range{ min = 0, max = 9 }]
#[!theme] X : int32 = 1
#[Doc{ text = "inner" }]
Y : int32 = 2
!theme = [!0, { color = "blue" }]
!0 = [Flag]
)"));

    roundtrip("typed and nested tails", P(R"(
package /p
A : int32 = 1
B : int32 : A = 2
C : Type { fields = [] }
D : C { E : int32 = 3 }
)"));

    roundtrip("usings and package mounts", P(R"(
package /p
using /a
using /b
X : int32 = 1
)"));

    roundtrip("ref scopes", P(R"(
package /p
A : int32 = 1
B : Type { fields = [ { name = "f", type = int32 } ] }
C : B { f = 1 }
D : int32 = ${/p/A}
E : int32 = ${./A}
)"));

    roundtrip("sequences and columns", P("package /p\nS : [int32][3] = [1, 2, 3]\n"));
}

// ---------------------------------------------------------------------------
// 3. Malformed input is rejected, not silently accepted
// ---------------------------------------------------------------------------
static void test_rejects_malformed() {
    Model out;
    std::string err;
    check(!json::model_from_json_string("not json", out, err), "non-json rejected");
    check(!json::model_from_json_string("[]", out, err), "array root rejected");
    check(!json::model_from_json_string("{}", out, err), "missing package rejected");

    // A well-formed JSON object with a bogus field type must fail, not corrupt.
    check(!json::model_from_json_string(R"({"package": 5, "entries": []})", out, err),
          "package of the wrong type rejected");
    check(!json::model_from_json_string(
              R"({"package": {"scope":"nope","up":0,"parts":[]}, "entries": []})", out, err),
          "unknown ref scope rejected");
    check(!json::model_from_json_string(
              R"({"package": null, "entries": [{"head": null, "typeargs": [],
                  "params": null, "tail": {"k":"bogus"}, "mounts": []}]})", out, err),
          "unknown tail kind rejected");
    check(!err.empty(), "rejections report an error");
}

// ---------------------------------------------------------------------------
// 4. JSON text is stable and diff-friendly
// ---------------------------------------------------------------------------
static void test_text_properties() {
    const Model m = P("package /p\nX : int32 = 1\n");
    const std::string a = json::model_to_json_string(m);
    const std::string b = json::model_to_json_string(m);
    check(a == b, "repeated encoding is byte-identical");

    // A value-only edit must change the JSON (values are carried).
    const Model m2 = P("package /p\nX : int32 = 2\n");
    check(json::model_to_json_string(m2) != a, "value change alters the JSON");

    // Compact vs pretty both decode to the same model.
    Model c1, c2;
    std::string err;
    check(json::model_from_json_string(json::model_to_json_string(m, -1), c1, err), "compact decodes");
    check(json::model_from_json_string(json::model_to_json_string(m, 2), c2, err), "pretty decodes");
    check(hash_model(c1) == hash_model(c2), "compact and pretty decode identically");
}

int main() {
    test_json_value();
    test_model_roundtrips();
    test_rejects_malformed();
    test_text_properties();

    std::cout << "JSON bridge tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
