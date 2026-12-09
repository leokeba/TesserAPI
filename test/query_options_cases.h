// The query's decisions (src/tesser/query_options.cpp), through the host copy
// of ESP-IDF's splitter (test/query_split.h): what ESP's readQuery() makes of
// a query string (docs/DESIGN.md section 10.2).
#pragma once

#include "check.h"
#include "query_split.h"
#include "tesser/query_options.h"

namespace query_options_cases {

using tesser::parseQueryOptions;
using tesser::Query;
using tesser::QueryText;
using tesser::test::httpdLookup;
using tesser::View;

namespace {

struct Parsed {
    tesser::Request request;
    QueryText text;
};

// True when `query` parses: no parameter present but invalid.
bool parses(const char* query, Parsed& out) { return parseQueryOptions(query, httpdLookup(query), out.request, out.text); }

}  // namespace

TEST(query_options_takes_the_documented_values) {
    Parsed p;
    // The bare sub goes last: ESP-IDF's splitter skips the pair after a bare
    // flag (its '=' ends the scan), so a valued parameter behind one is lost
    // (query_options_a_bare_flag_swallows_the_next_pair below).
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
    // Keys match without case, as ESP-IDF's splitter does.
    CHECK(parses("DEPTH=7", r));
    CHECK_EQ(r.request.query.depth, 7);
}

// ESP-IDF's splitter (httpd_query_key_value) ends its scan of a pair at the
// next '=', so a bare flag (?sub, without '=') swallows the pair behind it:
// its value never reaches any lookup. The flag itself still reads (flagParam
// scans the raw query), but a valued parameter after a bare one is lost.
// This is the splitter's behaviour, which readQuery() inherits, and it bites
// a real client: TesserUI sends the bare form followed by its options
// (web/src/client/http.ts builds "?sub&depth=D&keys=K&interval=100"), so the
// node subscribes with the default depth instead of the one asked. Pinned
// here so a change in the host copy (or the fix -- proposed card
// query-bare-flag-swallows-pair -- that parses the pairs itself) shows up.
TEST(query_options_a_bare_flag_swallows_the_next_pair) {
    Parsed p;
    CHECK(parses("sub&interval=250", p));
    CHECK(p.text.sub);
    CHECK_EQ(p.request.query.interval, 0u);  // lost to the splitter, not parsed
    Parsed q;
    CHECK(parses("sub=1&interval=250", q));
    CHECK_EQ(q.request.query.interval, 250u);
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
    CHECK(parseQueryOptions(nullptr, httpdLookup(nullptr), q.request, q.text));
    CHECK(q.request.query.depth == Query::kUnlimited);
    CHECK(!q.text.sub);
}

}  // namespace query_options_cases