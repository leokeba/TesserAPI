// The query's decisions and its splitter (src/tesser/query_options.cpp): what
// ESP's readQuery() makes of a query string (docs/DESIGN.md section 10.2).
#pragma once

#include "check.h"
#include "tesser/query_options.h"

namespace query_options_cases {

using tesser::parseQueryOptions;
using tesser::Query;
using tesser::QueryText;
using tesser::queryLookup;
using tesser::QueryValue;
using tesser::queryValue;
using tesser::View;

namespace {

struct Parsed {
    tesser::Request request;
    QueryText text;
};

// True when `query` parses: no parameter present but invalid.
bool parses(const char* query, Parsed& out) { return parseQueryOptions(query, queryLookup(query), out.request, out.text); }

}  // namespace

TEST(query_options_takes_the_documented_values) {
    Parsed p;
    CHECK(parses("depth=3&keys=a,b&exclude=c&view=hash&interval=250&changes=false"
                 "&events=toast&snapshot=false&remotes=false&persist=false&at=17"
                 "&shape=%7B%22a%22:1%7D&filename=a%20b.bin&sub",
                 p));
    CHECK_EQ(p.request.query.depth, 3);
    CHECK_EQ(p.text.keys, "a,b");
    CHECK_EQ(p.text.exclude, "c");
    CHECK(p.request.query.view == View::Hash);
    CHECK(p.text.sub);
    CHECK_EQ(p.request.query.interval, 250u);
    CHECK(!p.request.query.changes);
    CHECK(p.request.query.events);
    CHECK(p.request.query.eventHint == "toast");
    CHECK(!p.request.query.snapshot);
    CHECK(!p.request.query.remotes);
    CHECK(!p.request.query.persist);
    CHECK_EQ(p.request.query.at, 17u);
    CHECK_EQ(p.text.shape, "{\"a\":1}");  // percent-decoded
    CHECK_EQ(p.text.filename, "a b.bin");
    // The Query's views point into the text: they say the same.
    CHECK(p.request.query.keys == p.text.keys);
    CHECK(p.request.query.eventHint == p.text.eventHint);
}

TEST(query_options_takes_the_boundaries) {
    Parsed p;
    CHECK(parses("depth=0", p));
    CHECK_EQ(p.request.query.depth, 0);
    CHECK(parses("depth=255", p));
    CHECK_EQ(p.request.query.depth, 255);
    Parsed q;
    CHECK(parses("interval=0", q));
    CHECK_EQ(q.request.query.interval, 0u);
    CHECK(parses("at=1", q));
    CHECK_EQ(q.request.query.at, 1u);
    // The flag comes bare, empty or as a boolean.
    CHECK(parses("sub", q));
    CHECK(q.text.sub);
    CHECK(parses("a=1&sub&b=2", q));
    CHECK(q.text.sub);
    CHECK(parses("sub=", q));
    CHECK(q.text.sub);
    CHECK(parses("sub=true", q));
    CHECK(q.text.sub);
    CHECK(parses("sub=1", q));
    CHECK(q.text.sub);
    CHECK(parses("sub=0", q));
    CHECK(!q.text.sub);
    CHECK(parses("sub=false", q));
    CHECK(!q.text.sub);
    // events: a hint, or the booleans that only set `events`.
    CHECK(parses("events=false", q));
    CHECK(!q.request.query.events);
    CHECK(q.text.eventHint.empty());
    CHECK(parses("events=0", q));
    CHECK(!q.request.query.events);
    Parsed r;
    CHECK(parses("events=true", r));
    CHECK(r.request.query.events);
    CHECK(r.text.eventHint.empty());
    CHECK(parses("events=1", r));
    CHECK(r.request.query.events);
    CHECK(r.text.eventHint.empty());
    CHECK(parses("events=toast", r));
    CHECK(r.request.query.events);
    CHECK(r.request.query.eventHint == "toast");
    // Keys match without case, as ESP-IDF's splitter's do.
    CHECK(parses("DEPTH=7", r));
    CHECK_EQ(r.request.query.depth, 7);
}

// ESP-IDF's httpd_query_key_value looks for the next '=' from where a pair
// starts, so a bare flag ran into the pair behind it: "?sub&depth=2" lost its
// depth, and TesserUI sends that form. Our splitter ends a pair at its '&'.
TEST(query_options_a_bare_flag_keeps_the_next_pair) {
    Parsed p;
    CHECK(parses("sub&interval=250", p));
    CHECK(p.text.sub);
    CHECK_EQ(p.request.query.interval, 250u);
    Parsed q;
    CHECK(parses("sub&depth=2&keys=a,b&interval=100", q));
    CHECK(q.text.sub);
    CHECK_EQ(q.request.query.depth, 2);
    CHECK_EQ(q.text.keys, "a,b");
    CHECK_EQ(q.request.query.interval, 100u);
    Parsed r;
    CHECK(parses("depth=1&sub", r));
    CHECK(r.text.sub);
    CHECK_EQ(r.request.query.depth, 1);
}

TEST(query_options_splits_pairs) {
    char buf[16];
    // A bare key is found, with an empty value.
    CHECK(queryValue("sub&depth=2", "sub", buf, sizeof(buf)) == QueryValue::Found);
    CHECK_EQ(std::string(buf), "");
    // Keys match without case; the first occurrence wins.
    CHECK(queryValue("Depth=3&depth=4", "depth", buf, sizeof(buf)) == QueryValue::Found);
    CHECK_EQ(std::string(buf), "3");
    // A value keeps any '=' after the first, raw (not decoded).
    CHECK(queryValue("keys=a=b%2C", "keys", buf, sizeof(buf)) == QueryValue::Found);
    CHECK_EQ(std::string(buf), "a=b%2C");
    // Empty pairs, a key that is a prefix of another, and absent keys.
    CHECK(queryValue("&&depthx=1&&depth=5&", "depth", buf, sizeof(buf)) == QueryValue::Found);
    CHECK_EQ(std::string(buf), "5");
    CHECK(queryValue("dep=1&depthx", "depth", buf, sizeof(buf)) == QueryValue::NotFound);
    CHECK(queryValue("", "depth", buf, sizeof(buf)) == QueryValue::NotFound);
    CHECK(queryValue(nullptr, "depth", buf, sizeof(buf)) == QueryValue::NotFound);
    // A value that doesn't fit, its end included, is refused.
    CHECK(queryValue("keys=0123456789abcde", "keys", buf, sizeof(buf)) == QueryValue::Found);
    CHECK(queryValue("keys=0123456789abcdef", "keys", buf, sizeof(buf)) == QueryValue::Truncated);
    CHECK(queryValue("keys=1", "keys", buf, 0) == QueryValue::Truncated);
}

TEST(query_options_refuses_what_it_cannot_take) {
    const char* bad[] = {
        "depth=",          // empty
        "depth=-1",        // negative
        "depth=256",       // over the limit
        "depth=abc",       // not a number
        "depth=12345678901234567890",  // longer than the value buffer: truncated
        "interval=",
        "interval=-5",
        "interval=x",
        "changes=maybe",
        "snapshot=2",
        "remotes=off",
        "persist=yes",
        "at=0",
        "at=x",
        "at=12345678901234567890123",  // over 19 digits
        "events=",
        "sub=maybe",
        "view=bogus",
    };
    for (const char* query : bad) {
        Parsed p;
        CHECK(!parses(query, p));
    }
}

TEST(query_options_leaves_an_empty_query_alone) {
    Parsed p;
    CHECK(parses("", p));
    CHECK(p.request.query.depth == Query::kUnlimited);
    CHECK(p.request.query.view == View::Value);
    CHECK(p.request.query.changes);
    CHECK(p.request.query.events);
    CHECK(p.request.query.snapshot);
    CHECK(p.request.query.remotes);
    CHECK(p.request.query.persist);
    CHECK_EQ(p.request.query.interval, 0u);
    CHECK_EQ(p.request.query.at, 0u);
    CHECK(!p.text.sub);
    CHECK(p.text.keys.empty());
    CHECK(p.text.exclude.empty());
    CHECK(p.text.shape.empty());
    CHECK(p.text.filename.empty());
    CHECK(p.text.eventHint.empty());
    // No query at all: the same defaults, and nothing is looked up.
    Parsed q;
    CHECK(parseQueryOptions(nullptr, queryLookup(nullptr), q.request, q.text));
    CHECK(q.request.query.depth == Query::kUnlimited);
    CHECK(!q.text.sub);
}

}  // namespace query_options_cases