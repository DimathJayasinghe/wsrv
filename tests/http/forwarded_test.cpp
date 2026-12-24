// SPDX-License-Identifier: Apache-2.0
// The syntax of the Forwarded header (RFC 7239 section 4, ADR-0029 amendment A1): where its
// elements begin and end, and what the `for` parameter of one element says.
#include "http/forwarded.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

namespace {

using wsrv::forwarded_for;

std::vector<std::string> split(std::string_view line, std::size_t max = 32) {
    std::vector<std::string_view> views;
    EXPECT_TRUE(wsrv::split_forwarded_elements(line, max, views)) << line;
    return {views.begin(), views.end()};
}

using Elements = std::vector<std::string>;

TEST(ForwardedElements, SplitAtCommasWithTheWhitespaceAroundThem) {
    EXPECT_EQ(split("for=192.0.2.43, for=198.51.100.17"),
              (Elements{"for=192.0.2.43", "for=198.51.100.17"}));  // RFC 7239 section 4
    EXPECT_EQ(split(R"(for=192.0.2.43,for="[2001:db8:cafe::17]",for=unknown)"),
              (Elements{"for=192.0.2.43", R"(for="[2001:db8:cafe::17]")", "for=unknown"}));  // 7.1
    EXPECT_EQ(split("for=a \t,\t for=b"), (Elements{"for=a", "for=b"}));
}

TEST(ForwardedElements, ACommaInsideAQuotedStringIsNotASeparator) {
    EXPECT_EQ(split(R"(for=1.2.3.4;by="a,b", for=5.6.7.8)"),
              (Elements{R"(for=1.2.3.4;by="a,b")", "for=5.6.7.8"}));
    // RFC 9110 section 5.6.4: \" inside a quoted-string is a quote, not its end.
    EXPECT_EQ(split(R"(by="a\",b", for=x)"), (Elements{R"(by="a\",b")", "for=x"}));
    // Outside quotes a backslash is an ordinary (invalid) character.
    EXPECT_EQ(split(R"(for=a\, for=b)"), (Elements{R"(for=a\)", "for=b"}));
}

TEST(ForwardedElements, AQuoteLeftOpenRunsToTheEndOfTheLine) {
    // A client that opens a quote swallows what a proxy appends to its line: one element.
    EXPECT_EQ(split(R"(for="x, for=203.0.113.7)"), (Elements{R"(for="x, for=203.0.113.7)"}));
    EXPECT_EQ(split(R"(for="x\)"), (Elements{R"(for="x\)"}));
}

TEST(ForwardedElements, EmptyElementsAreKept) {
    EXPECT_EQ(split("for=a,,for=b"), (Elements{"for=a", "", "for=b"}));
    EXPECT_EQ(split("for=a,"), (Elements{"for=a", ""}));
    EXPECT_EQ(split(""), (Elements{""}));
    EXPECT_EQ(split(" , "), (Elements{"", ""}));
}

TEST(ForwardedElements, NoMoreThanTheCapAcrossCalls) {
    std::vector<std::string_view> out;
    EXPECT_TRUE(wsrv::split_forwarded_elements("for=a, for=b", 3, out));
    EXPECT_TRUE(wsrv::split_forwarded_elements("for=c", 3, out));  // exactly the cap
    EXPECT_EQ(out.size(), 3U);
    EXPECT_FALSE(wsrv::split_forwarded_elements("for=d", 3, out));
    std::vector<std::string_view> fresh;
    EXPECT_FALSE(wsrv::split_forwarded_elements("a,b,c", 2, fresh));
}

TEST(ForwardedFor, TheExamplesOfTheRfc) {
    EXPECT_EQ(forwarded_for(R"(for="_gazonk")"), "_gazonk");
    EXPECT_EQ(forwarded_for(R"(For="[2001:db8:cafe::17]:4711")"), "[2001:db8:cafe::17]:4711");
    EXPECT_EQ(forwarded_for("for=192.0.2.60;proto=http;by=203.0.113.43"), "192.0.2.60");
    EXPECT_EQ(forwarded_for("for=198.51.100.17;by=203.0.113.60;proto=http;host=example.com"),
              "198.51.100.17");
    EXPECT_EQ(forwarded_for("for=unknown"), "unknown");
}

TEST(ForwardedFor, AQuotedStringIsUnquoted) {
    EXPECT_EQ(forwarded_for(R"(for="192.0.2.43:47011")"), "192.0.2.43:47011");
    EXPECT_EQ(forwarded_for(R"(for="\[2001:db8::1\]")"), "[2001:db8::1]");  // quoted-pairs
    EXPECT_EQ(forwarded_for(R"(for="")"), "");  // valid syntax; names no address
    EXPECT_EQ(forwarded_for(R"(proto=http;for="a;b")"), "a;b");
}

TEST(ForwardedFor, EmptyPairsAreAllowed) {
    EXPECT_EQ(forwarded_for(";for=a;;"), "a");
}

TEST(ForwardedFor, NothingWithoutExactlyOneFor) {
    for (const std::string_view element : {"", ";", "proto=http", "by=203.0.113.43;proto=https"}) {
        EXPECT_FALSE(forwarded_for(element).has_value()) << element;
    }
    // RFC 7239 section 4: a parameter MUST NOT occur more than once; names are case-insensitive.
    for (const std::string_view element : {"for=a;for=b", "For=a;fOR=b", "by=x;by=y;for=a"}) {
        EXPECT_FALSE(forwarded_for(element).has_value()) << element;
    }
}

TEST(ForwardedFor, NothingForAnythingOutsideTheGrammar) {
    for (const std::string_view element : {
             "for=a; proto=http",  // no whitespace inside an element
             "for = a",
             "for=a ",
             " for=a",
             "for=",      // a value is a token or a quoted-string
             "=a;for=b",  // a name is a token
             "f r=a",
             "for",
             "for=a@b",              // '@' is not a token character
             "for=192.0.2.43:4711",  // ':' neither: a port needs quotes
             "for=[2001:db8::1]",    // nor '[': IPv6 needs quotes
             R"(for="abc)",          // unclosed
             R"(for="a"b)",          // nothing may follow the closing quote but ';'
             R"(for="a\)",
             "for=\"a\x01\"",  // a control character inside quotes
             "for=a;by",
         }) {
        EXPECT_FALSE(forwarded_for(element).has_value()) << element;
    }
}

}  // namespace
