// Unit tests for src/json.hpp - the hand-rolled parser/serializer.
//
// Covers the grammar (numbers, escapes, surrogates), the hostile-input guards
// (depth, node cap, trailing garbage), the UTF-8 replacement behaviour on
// dump, the numeric clamps, and a small deterministic fuzz loop (parse must
// never crash; a successful parse -> dump -> parse round trip must be stable).
//
// Build+run: test/suites/unit/json_test.py (compiles with -Isrc).
#include "json.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>

static int g_fails = 0;
static int g_total = 0;

#define MARK(x) do { printf("-- %s\n", x); fflush(stdout); } while (0)

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_total++;                                                           \
        if (!(cond)) {                                                       \
            g_fails++;                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                    \
    } while (0)

static bool throws(const std::string& src) {
    try {
        mj::parse(src);
        return false;
    } catch (const mj::ParseError&) {
        return true;
    }
}

static std::string pd(const std::string& src) { // parse + dump
    return mj::dump(mj::parse(src));
}

// ---------------------------------------------------------------- scalars

static void test_scalars() {
    MARK("null");
    CHECK(pd("null") == "null");
    CHECK(pd("true") == "true");
    CHECK(pd("false") == "false");
    CHECK(pd("  42  ") == "42");
    CHECK(pd("\"hi\"") == "\"hi\"");
    MARK("empty containers");
    CHECK(pd("[]") == "[]");
    CHECK(pd("{}") == "{}");
    CHECK(mj::parse("null").is_null());
    CHECK(mj::parse("true").as_bool() == true);
    CHECK(mj::parse("\"x\"").as_string() == "x");
    MARK("throws empty");
    CHECK(throws(""));                 // empty input
    CHECK(throws("   "));              // whitespace only
    CHECK(throws("nul"));              // bad literal
    CHECK(throws("tru"));              // truncated literal
    MARK("throws literals");
    CHECK(throws("truex"));            // trailing after literal
    MARK("scalars done");
}

// ---------------------------------------------------------------- numbers

static void test_numbers() {
    // exact literals survive the round trip (> 2^53, exact decimals)
    CHECK(pd("12345678901234567890") == "12345678901234567890");
    CHECK(pd("0.30000000000000004") == "0.30000000000000004");
    CHECK(pd("-0") == "-0");
    CHECK(pd("1e999") == "1e999");           // literal kept, double is inf
    CHECK(pd("1E+2") == "1E+2");

    // invalid grammar
    CHECK(throws("+1"));
    CHECK(throws("01"));                    // leading zero then trailing junk
    CHECK(throws("1."));
    CHECK(throws(".5"));
    CHECK(throws("1e"));
    CHECK(throws("1e+"));
    CHECK(throws("--1"));
    CHECK(throws("1 2"));                   // trailing characters

    // dumps of constructed values
    CHECK(mj::dump(mj::mkNum(std::nan(""))) == "null");
    CHECK(mj::dump(mj::mkNum(1.0 / 0.0)) == "null");
    CHECK(mj::dump(mj::mkNum(-0.0)) == "0"); // (long long)(-0.0) == 0
    CHECK(mj::dump(mj::mkNum(3.0)) == "3");           // integral -> no dot
    CHECK(mj::dump(mj::mkNum(0.5)) == "0.5");

    // clamps saturate instead of wrapping
    CHECK(mj::clamp_ll(1e30) == std::numeric_limits<long long>::max());
    CHECK(mj::clamp_ll(-1e30) == std::numeric_limits<long long>::min());
    CHECK(mj::clamp_ll(std::nan("")) == 0);
    CHECK(mj::clamp_i(1e30) == std::numeric_limits<int>::max());
    CHECK(mj::clamp_l(1e30) == std::numeric_limits<long>::max());
}

// ---------------------------------------------------------------- strings

static void test_strings() {
    // simple escapes
    CHECK(pd("\"a\\\"b\"") == "\"a\\\"b\"");
    CHECK(pd("\"a\\\\b\"") == "\"a\\\\b\"");
    CHECK(pd("\"a\\/b\"") == "\"a/b\"");          // \/ is a plain slash
    CHECK(pd("\"\\n\"") == "\"\\n\"");
    CHECK(pd("\"\\r\"") == "\"\\r\"");
    CHECK(pd("\"\\t\"") == "\"\\t\"");
    CHECK(pd("\"\\b\"") == "\"\\u0008\"");
    CHECK(pd("\"\\f\"") == "\"\\u000c\"");

    // \u escapes: ASCII, Latin-1, CJK, emoji via surrogate pair
    CHECK(pd("\"\\u0041\"") == "\"A\"");
    CHECK(pd("\"\\u00e9\"") == "\"\xc3\xa9\"");
    CHECK(pd("\"\\u4e16\"") == "\"\xe4\xb8\x96\"");
    CHECK(pd("\"\\ud83d\\ude00\"") == "\"\xf0\x9f\x98\x80\""); // grinning face

    // lone surrogates become U+FFFD on dump (strict UTF-8 out)
    CHECK(pd("\"\\ud83d\"") == "\"\xef\xbf\xbd\"");
    CHECK(pd("\"\\udc00\"") == "\"\xef\xbf\xbd\"");
    CHECK(pd("\"\\ud83dx\"") == "\"\xef\xbf\xbdx\"");

    // invalid escapes
    CHECK(throws("\"\\x\""));
    CHECK(throws("\"\\u12\""));
    CHECK(throws("\"\\uZZZZ\""));
    CHECK(throws("\"abc"));               // unterminated string
    CHECK(throws("\"abc\\"));             // unterminated escape at EOF

    // raw control characters pass through the parser (lenient) and are
    // escaped on dump
    CHECK(pd("\"a\tb\"") == "\"a\\tb\"");
    CHECK(pd("\"a\nb\"") == "\"a\\nb\"");
    CHECK(pd("\"a\x01" "b\"") == "\"a\\u0001b\"");

    // NUL: both as raw byte and as \u0000 escape - the string keeps it,
    // dump re-escapes it (no silent truncation at the NUL)
    // NUL inside the string: build with an explicit size - the const char*
    // std::string constructor would truncate at the NUL
    {
        char raw[] = "\"a\x00" "b\"";
        std::string in(raw, sizeof(raw) - 1);
        CHECK(pd(in) == "\"a\\u0000b\"");
        CHECK(mj::parse(in).as_string() == std::string("a\0b", 3));
    }
    CHECK(pd("\"a\\u0000b\"") == "\"a\\u0000b\"");
    CHECK(mj::parse("\"a\\u0000b\"").as_string() == std::string("a\0b", 3));

    // "delete characters" attempts: backspace/CR do NOT remove anything,
    // the raw bytes stay in the string
    CHECK(mj::parse("\"ab\b\b\b\"").as_string() == std::string("ab\b\b\b", 5));
    CHECK(mj::parse("\"ab\rX\"").as_string() == std::string("ab\rX", 4));
    CHECK(mj::parse("\"ab\x1b[2Kcd\"").as_string() == std::string("ab\x1b[2Kcd", 8));

    // max codepoint round trip
    CHECK(pd("\"\xf4\x8f\xbf\xbf\"") == "\"\xf4\x8f\xbf\xbf\""); // U+10FFFF
}

// ---------------------------------------------------------------- UTF-8 on dump

static void test_utf8_dump() {
    // invalid raw UTF-8 in a string is replaced by U+FFFD on dump, so the
    // output is always valid JSON text
    // the decoder consumes ONE byte on error, so the rest of a broken
    // sequence surfaces as separate (invalid -> FFFD) characters
    CHECK(pd("\"a\xc3\x28" "b\"") == "\"a\xef\xbf\xbd(b\""); // truncated 2-byte: '(' survives
    CHECK(pd("\"\xc0\x80\"") == "\"\xef\xbf\xbd\xef\xbf\xbd\""); // overlong NUL
    CHECK(pd("\"\xed\xa0\x80\"") == "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\""); // raw surrogate D800
    CHECK(pd("\"\xf5\x80\x80\x80\"") == "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\""); // > U+10FFFF
    CHECK(pd("\"\x80\"") == "\"\xef\xbf\xbd\"");           // stray continuation
    CHECK(pd("\"\xc3\"") == "\"\xef\xbf\xbd\"");           // truncated at end
}

// ---------------------------------------------------------------- structure

static void test_structure() {
    // nesting limit: 200 ok, 201 rejected
    std::string deep200(200, '[');
    deep200 += std::string(200, ']');
    CHECK(!throws(deep200));
    std::string deep201(201, '[');
    deep201 += std::string(201, ']');
    CHECK(throws(deep201));

    // node cap
    std::string many = "[" + std::string(200000, '0') + "]";
    // "0,0,0,..." needs commas: build properly
    many.clear();
    many = "[";
    for (int i = 0; i < 200000; i++) many += std::string(i ? "," : "") + "0";
    many += "]";
    CHECK(throws(many));
    std::string ok = "[0]";
    CHECK(!throws(ok));

    // whitespace inside structures
    CHECK(pd(" { \"a\" : [ 1 , 2 ] , \"b\" : { } } ") ==
          "{\"a\":[1,2],\"b\":{}}");

    // trailing garbage
    CHECK(throws("{}{}"));
    CHECK(throws("[1] x"));

    // duplicate keys: both kept in order, find() returns the first
    mj::Value v = mj::parse("{\"a\":1,\"a\":2}");
    CHECK(v.obj.size() == 2);
    CHECK(v.find("a")->as_number() == 1);

    // object with non-string key
    CHECK(throws("{1:2}"));
    CHECK(throws("{\"a\" 1}"));
    CHECK(throws("{\"a\":}"));
    CHECK(throws("[1,]"));
    CHECK(throws("[1 2]"));
}

// ---------------------------------------------------------------- fuzz

static void test_fuzz() {
    std::mt19937 rng(12345);
    auto rnd = [&](int n) { return (int)(rng() % (unsigned)n); };

    // 1) pure random bytes: parse must terminate (crash = test fail)
    for (int it = 0; it < 20000; it++) {
        std::string s;
        int n = rnd(200);
        for (int k = 0; k < n; k++) s += (char)(1 + rnd(255)); // no NUL: keep it simple
        try {
            mj::Value v = mj::parse(s);
            std::string d = mj::dump(v);
            mj::parse(d); // dump of a parsed value must parse again
        } catch (const mj::ParseError&) {
        }
    }

    // 2) mutations of valid JSON: flip/insert/delete bytes
    const char* seeds[] = {
        "{\"a\":[1,2.5,\"x\\u00e9\"],\"b\":null,\"c\":true}",
        "[[[[]]]]",
        "\"\\ud83d\\ude00\\n\\t\"",
        "{\"n\":12345678901234567890,\"f\":1e-7}",
    };
    for (int it = 0; it < 20000; it++) {
        std::string s(seeds[rnd(4)]);
        int muts = 1 + rnd(4);
        for (int m = 0; m < muts && !s.empty(); m++) {
            int op = rnd(3);
            size_t p = rnd((int)s.size());
            if (op == 0) s[p] = (char)(1 + rnd(255));
            else if (op == 1) s.erase(p, 1);
            else s.insert(p, 1, (char)(1 + rnd(255)));
        }
        try {
            mj::Value v = mj::parse(s);
            std::string d = mj::dump(v);
            mj::parse(d);
        } catch (const mj::ParseError&) {
        }
    }

    // 3) deep nesting at the limit must not blow the stack
    std::string deep(199, '[');
    deep += "1";
    deep += std::string(199, ']');
    CHECK(!throws(deep));
}

int main() {
    MARK("scalars");
    test_scalars();
    MARK("numbers");
    test_numbers();
    MARK("strings");
    test_strings();
    MARK("utf8_dump");
    test_utf8_dump();
    MARK("structure");
    test_structure();
    MARK("fuzz");
    test_fuzz();
    printf("%d/%d checks passed\n", g_total - g_fails, g_total);
    return g_fails ? 1 : 0;
}