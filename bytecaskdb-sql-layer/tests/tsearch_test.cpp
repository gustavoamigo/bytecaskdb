// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Text search values (sql/tsearch.cppm, docs/text_search_design.md): each
// result recorded from PostgreSQL 17.12 in a C.UTF-8 database. The text,
// binary and stored forms of both types and the way between them, errors
// with their SQLSTATEs, notices kept once by the innermost Scope, and the
// bounds of a call: memory, cancel, deadline and stack.

#include <catch2/catch_test_macros.hpp>

#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <new>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

import bytecask.sql.sqlstate;
import bytecask.sql.tsearch;

#include "bytecaskdb-sql-layer/tests/fuzz/tsearch_properties.h"

using namespace bytecask::sql;
namespace ts = bytecask::sql::tsearch;
using ts::Form;
using ts::QueryFrom;
using ts::VectorFrom;

namespace {

auto config(std::string_view name) -> ts::Config {
  auto c = ts::config_named(name);
  REQUIRE(c.has_value());
  return *c;
}

auto document(std::string_view name, std::string_view text) -> std::string {
  auto v = ts::vector(VectorFrom::Document, config(name), text, Form::Text);
  REQUIRE(v.has_value());
  return *v;
}

auto search(QueryFrom from, std::string_view text, std::string_view name = "english") -> std::string {
  auto q = ts::query(from, config(name), text, Form::Text);
  REQUIRE(q.has_value());
  return *q;
}

auto hex(std::string_view bytes) -> std::string {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  for (auto b : std::as_bytes(std::span{bytes})) {
    out += kDigits[std::to_integer<std::size_t>(b >> 4)];
    out += kDigits[std::to_integer<std::size_t>(b & std::byte{15})];
  }
  return out;
}

auto matches(std::string_view vector, std::string_view query) -> bool {
  auto v = ts::vector(VectorFrom::Text, ts::Config::Simple, vector, Form::Value);
  auto q = ts::query(QueryFrom::Text, ts::Config::Simple, query, Form::Value);
  REQUIRE(v.has_value());
  REQUIRE(q.has_value());
  auto r = ts::matches(*v, *q);
  REQUIRE(r.has_value());
  return *r;
}

// A document PostgreSQL's parser reads in time quadratic in its length.
auto slow_document(int repeats) -> std::string {
  std::string out;
  for (int i = 0; i < repeats; ++i) out += "a_";
  return out;
}

using Why = ts::Failure::Why;

}  // namespace

TEST_CASE("tsearch: the configurations are the 29 PostgreSQL installs", "[sql][tsearch]") {
  auto known = 0;
  for (int n = 0; n < 256; ++n) {
    auto name = ts::config_name(static_cast<ts::Config>(n));
    if (name.empty()) continue;
    ++known;
    CHECK(ts::config_named(name) == static_cast<ts::Config>(n));
  }
  CHECK(known == 29);
  CHECK(ts::config_named("simple") == ts::Config::Simple);
  for (const auto* other : {"", "English", "klingon", "pg_catalog.english"}) CHECK_FALSE(ts::config_named(other).has_value());
}

TEST_CASE("tsearch: a document's lexemes are PostgreSQL 17's", "[sql][tsearch]") {
  CHECK(document("english", "The Fat Rats ate the cat's 2 mice at http://example.com/a?b, 10.5% café") ==
        "'/a?b,':13 '10.5':14 '2':8 'ate':4 'café':15 'cat':6 'example.com':12 'example.com/a?b,':11 'fat':2 'mice':9 'rat':3");
  CHECK(document("simple", "The Fat Rats") == "'fat':2 'rats':3 'the':1");
  CHECK(document("german", "Die Häuser und die Bücher") == "'buch':5 'haus':2");
  CHECK(document("russian", "Книги на столе") == "'книг':1 'стол':3");
  CHECK(document("arabic", "الكتب في المكتبة") == "'في':2 'كتب':1 'مكتب':3");
  // Under C.UTF-8 a curly quote is no letter, and É is lowered.
  CHECK(document("english", "“quoted” words, it’s Bob’s CAFÉ") == "'bob':5 'café':7 'quot':1 'word':2");
  CHECK(document("english", "").empty());
  CHECK(document("english", "the of").empty());
}

TEST_CASE("tsearch: words are divided and stemmed where PostgreSQL 17 divides and stems them", "[sql][tsearch]") {
  // A mark on a letter is part of its word: Hindi's vowel signs.
  CHECK(document("simple", "हिन्दी में किताबें") == "'किताबें':3 'में':2 'हिन्दी':1");
  CHECK(document("hindi", "हिन्दी में किताबें") == "'किताब':3 'म':2 'हिन्द':1");
  // Of the marks, a letter written above another begins one, an accent does not.
  CHECK(document("simple", "\u0363a x\u1DE6y \u0301a") == "'a':3 'x\u1DE6y':2 '\u0363a':1");
  for (std::string_view letter : {"\u0363", "\u036F", "\u1DD3", "\u1DE6"}) {
    CHECK(document("simple", std::string{letter} + "a") == "'" + std::string{letter} + "a':1");
  }
  for (std::string_view accent : {"\u0362", "\u1DD2"}) CHECK(document("simple", std::string{accent} + "a") == "'a':1");
  // In a tag an em space is a space; a no-break space and a next line are none.
  for (std::string_view space : {"\u2003", "\u1680"}) CHECK(document("simple", "<a" + std::string{space} + "b>x") == "'x':1");
  for (std::string_view none : {"\u0085", "\u00A0", "\u2007", "\u202F"}) {
    CHECK(document("simple", "<a" + std::string{none} + "b>x") == "'a':1 'b':2 'x':3");
  }
  CHECK(document("simple", "<p\u00A0x> <p\u2003x> z") == "'p':1 'x':2 'z':3");
  CHECK(document("simple", "<p\u2003x=1> <p\u00A0x=1> z") == "'1':3 'p':1 'x':2 'z':4");
  CHECK(document("simple", "<a href\u00A0=\"b c\">x</a> y") == "'a':1 'b':3 'c':4 'href':2 'x':5 'y':6");
  CHECK(document("simple", "<a href\u2003=\"b c\">x</a> y") == "'x':1 'y':2");
  // A fullwidth digit is a hexadecimal digit of an entity.
  CHECK(document("simple", "&#x\uFF21; &#xA; &#\uFF11; x&#x\uFF41b;y") == "'x':3 'x\uFF41':1 'x\uFF41b':4 'y':5 '\uFF11':2");
  // A word of more than 1,000 bytes is kept whole.
  const std::string longest = std::string(993, 'a') + "running", longer = "a" + longest;
  CHECK(document("english", longest) == "'" + std::string(993, 'a') + "run':1");
  CHECK(document("english", longer) == "'" + longer + "':1");
  // In Russian, ASCII words and their hyphenated parts are stemmed as English.
  CHECK(document("russian", "running-книги бегущие-dogs well-known-cats") ==
        "'cat':10 'dog':6 'known':9 'run':2 'running-книг':1 'well':8 'well-known-cat':7 'бегущ':5 'бегущие-dogs':4 'книг':3");
  // A path is no word: not stemmed.
  CHECK(document("english", "http://example.com/running/dogs /usr/running/dogs") ==
        "'/running/dogs':3 '/usr/running/dogs':4 'example.com':2 'example.com/running/dogs':1");
}

TEST_CASE("tsearch: the five functions make PostgreSQL 17's queries", "[sql][tsearch]") {
  CHECK(search(QueryFrom::To, "fat & (rats | !cat:*A) <-> mice") == "'fat' & ( 'rat' | !'cat':*A ) <-> 'mice'");
  CHECK(search(QueryFrom::Plain, "The Fat & Rats") == "'fat' & 'rat'");
  CHECK(search(QueryFrom::Phrase, "The Fat of the Rats") == "'fat' <3> 'rat'");
  CHECK(search(QueryFrom::Web, "\"fat rat\" or cat -dog") == "'fat' <-> 'rat' | 'cat' & !'dog'");
  CHECK(search(QueryFrom::Web, "the").empty());
}

TEST_CASE("tsearch: a value's text and binary forms are PostgreSQL 17's, and read back as it", "[sql][tsearch]") {
  constexpr auto kSimple = ts::Config::Simple;
  struct Case {
    std::string_view in, text, binary;
  };
  for (const auto& c : {Case{"b a:1A", "'a':1A 'b'", "0000000261000001c00162000000"}, Case{"'a b':3A,1 c", "'a b':1,3A 'c'", ""},
                        Case{"", "", "00000000"}}) {
    INFO(c.in);
    auto value = ts::vector(VectorFrom::Text, kSimple, c.in, Form::Value);
    REQUIRE(value.has_value());
    auto text = ts::vector(VectorFrom::Value, kSimple, *value, Form::Text);
    auto binary = ts::vector(VectorFrom::Value, kSimple, *value, Form::Binary);
    REQUIRE(text.has_value());
    REQUIRE(binary.has_value());
    CHECK(*text == c.text);
    if (!c.binary.empty()) CHECK(hex(*binary) == c.binary);
    CHECK(ts::vector(VectorFrom::Text, kSimple, *text, Form::Value).value_or("") == *value);
    CHECK(ts::vector(VectorFrom::Binary, kSimple, *binary, Form::Value).value_or("") == *value);
  }
  for (const auto& c : {Case{"a:*B & !c", "'a':*B & !'c'", "000000040202020101000063000104016100"},
                        Case{"a <3> b", "'a' <3> 'b'", "000000030204000301000062000100006100"}, Case{"", "", "00000000"}}) {
    INFO(c.in);
    auto value = ts::query(QueryFrom::Text, kSimple, c.in, Form::Value);
    REQUIRE(value.has_value());
    auto text = ts::query(QueryFrom::Value, kSimple, *value, Form::Text);
    auto binary = ts::query(QueryFrom::Value, kSimple, *value, Form::Binary);
    REQUIRE(text.has_value());
    REQUIRE(binary.has_value());
    CHECK(*text == c.text);
    CHECK(hex(*binary) == c.binary);
    CHECK(ts::query(QueryFrom::Text, kSimple, *text, Form::Value).value_or("") == *value);
    // tsqueryrecv keeps its words in another order than tsqueryin, so the
    // values may differ where the queries don't.
    auto received = ts::query(QueryFrom::Binary, kSimple, *binary, Form::Value);
    REQUIRE(received.has_value());
    CHECK(ts::query(QueryFrom::Value, kSimple, *received, Form::Text).value_or("") == c.text);
    CHECK(ts::query(QueryFrom::Value, kSimple, *received, Form::Binary).value_or("") == *binary);
  }
}

TEST_CASE("tsearch: @@ of weights, prefixes, phrases and NOT is PostgreSQL 17's", "[sql][tsearch]") {
  constexpr std::string_view kDoc = "'big':2A 'bigger' 'cat':1,5B 'dog':3";
  for (const auto* yes : {"cat", "cat & dog", "cat | cow", "!cow", "big:A", "big:*", "ca:*B", "cat <-> big", "cat <2> dog",
                          "dog <2> cat:B", "cat <-> (big | cow)", "!cow <-> dog"}) {
    INFO(yes);
    CHECK(matches(kDoc, yes));
  }
  for (const auto* no : {"cow", "cat & cow", "!cat", "big:B", "co:*", "big <-> cat", "cat <-> dog", "bigger <-> cat", ""}) {
    INFO(no);
    CHECK_FALSE(matches(kDoc, no));
  }
}

TEST_CASE("tsearch: the functions and operators over both types are PostgreSQL 17's", "[sql][tsearch]") {
  using enum ts::Function;
  using Args = ts::Arguments;
  auto vector = [](std::string_view text) { return ts::vector(VectorFrom::Text, ts::Config::Simple, text, Form::Value).value(); };
  auto query = [](std::string_view text) { return ts::query(QueryFrom::Text, ts::Config::Simple, text, Form::Value).value(); };
  auto as_vector = [](ts::Function f, const Args& args) {
    return ts::vector(VectorFrom::Value, ts::Config::Simple, ts::call(f, args).value().data, Form::Text).value();
  };
  auto as_query = [](ts::Function f, const Args& args) {
    return ts::query(QueryFrom::Value, ts::Config::Simple, ts::call(f, args).value().data, Form::Text).value();
  };
  const auto doc = vector("big:2A bigger cat:1,5B dog:3");
  CHECK(as_vector(Strip, {.first = doc}) == "'big' 'bigger' 'cat' 'dog'");
  CHECK(ts::call(Length, {.first = doc}).value().number == 4);
  CHECK(as_vector(SetWeight, {.first = doc, .weight = 'C'}) == "'big':2C 'bigger' 'cat':1C,5C 'dog':3C");
  CHECK(as_vector(SetWeight, {.first = doc, .weight = 'd'}) == "'big':2 'bigger' 'cat':1,5 'dog':3");
  const std::vector<std::string_view> words{"dog", "cow", "cat"};
  CHECK(as_vector(SetWeightOf, {.first = doc, .strings = words, .weight = 'A'}) == "'big':2A 'bigger' 'cat':1A,5A 'dog':3A");
  CHECK(as_vector(Concat, {.first = doc, .second = vector("cat:1A cow")}) == "'big':2A 'bigger' 'cat':1,5B,6A 'cow' 'dog':3");
  const std::vector<std::string_view> strings{"The fat cats", "", "sat on dogs"};
  CHECK(as_vector(OfStrings, {.strings = strings, .config = config("english")}) == "'cat':3 'dog':7 'fat':2 'sat':5");

  const auto a = query("a | b"), b = query("!c");
  CHECK(as_query(And, {.first = a, .second = b}) == "( 'a' | 'b' ) & !'c'");
  CHECK(as_query(Or, {.first = a, .second = query("")}) == "'a' | 'b'");
  CHECK(as_query(Not, {.first = a}) == "!( 'a' | 'b' )");
  CHECK(as_query(Phrase, {.first = a, .second = query("d"), .number = 1}) == "( 'a' | 'b' ) <-> 'd'");
  CHECK(as_query(Phrase, {.first = a, .second = query("d"), .number = 16384}) == "( 'a' | 'b' ) <16384> 'd'");
  CHECK(ts::call(NumNode, {.first = query("(a & !b) | c")}).value().number == 6);
  CHECK(ts::call(QueryTree, {.first = query("a & !b")}).value().data == "'a'");
  CHECK(ts::call(QueryTree, {.first = query("!b")}).value().data == "T");
  CHECK(ts::call(QueryTree, {.first = query("")}).value().data.empty());

  const auto cat = query("cat & dog");
  CHECK(ts::call(Rank, {.first = doc, .second = cat}).value().rank == 0.2760977F);
  CHECK(ts::call(Rank, {.first = doc, .second = cat, .number = 3}).value().rank == 0.021361835F);
  CHECK(ts::call(RankCd, {.first = doc, .second = cat}).value().rank == 0.13F);
  CHECK(ts::call(RankCd, {.first = doc, .second = cat, .weights = {.values = {0.5F, 0.5F, 0.5F, 0.5F}}}).value().rank == 0.5F);

  constexpr std::string_view kText = "The fat cats sat on the mat with other cats";
  CHECK(ts::call(Headline, {.first = query("cat"), .text = kText, .config = config("english")}).value().data ==
        "The fat <b>cats</b> sat on the mat with other <b>cats</b>");
  CHECK(ts::call(Headline, {.first = query("cat"), .text = kText, .options = "StartSel=<<, StopSel=>>, MaxWords=4, MinWords=2",
                            .config = config("english")}).value().data == "other <<cats>>");
}

TEST_CASE("tsearch: a function's error is PostgreSQL's", "[sql][tsearch]") {
  using enum ts::Function;
  using Args = ts::Arguments;
  const auto doc = ts::vector(VectorFrom::Text, ts::Config::Simple, "a:1", Form::Value).value();
  const auto word = ts::query(QueryFrom::Text, ts::Config::Simple, "a", Form::Value).value();
  auto failure = [](ts::Function f, const Args& args) -> std::pair<std::string, std::string> {
    auto r = ts::call(f, args);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().why == Why::Error);
    return {std::string{r.error().state.view()}, r.error().message};
  };
  using Error = std::pair<std::string, std::string>;
  CHECK(failure(SetWeight, {.first = doc, .weight = 'x'}) == Error{"22023", "unrecognized weight: \"x\""});
  for (auto distance : {-1, 16385}) {
    CHECK(failure(Phrase, {.first = word, .second = word, .number = distance}) ==
          Error{"22023", "distance in phrase operator must be an integer value between zero and 16384 inclusive"});
  }
  auto rank = [&](ts::Weights weights) { return failure(Rank, {.first = doc, .second = word, .weights = std::move(weights)}); };
  CHECK(rank({.values = {0.1F, 0.2F, 0.4F}}) == Error{"2202E", "array of weight is too short"});
  CHECK(rank({.values = {0.1F, 0.2F, 0.4F, 1.5F}}) == Error{"22023", "weight out of range"});
  CHECK(rank({.values = {0.1F, 0.2F, 0.4F, 1.0F}, .nulls = true}) == Error{"22004", "array of weight must not contain nulls"});
  CHECK(rank({.dimensions = 2}) == Error{"2202E", "array of weight must be one-dimensional"});
  auto headline = [&](std::string_view options) {
    return failure(Headline, {.first = word, .text = "a", .options = options, .config = ts::Config::Simple});
  };
  CHECK(headline("foo=1") == Error{"22023", "unrecognized headline parameter: \"foo\""});
  CHECK(headline("MinWords=9, MaxWords=2") == Error{"22023", "MinWords must be less than MaxWords"});
  CHECK(headline("MaxWords") == Error{"42601", "invalid parameter list format: \"MaxWords\""});
}

TEST_CASE("tsearch: a configuration's name is read as PostgreSQL's regconfig input reads it", "[sql][tsearch]") {
  auto is = [](std::string_view text) { return ts::config_of(text); };
  for (const auto* name : {"english", "ENGLISH", "pg_catalog.english", "  pg_catalog . English ", "\"english\"", "pg_catalog.\"english\""}) {
    INFO(name);
    CHECK(is(name) == config("english"));
  }
  struct Case {
    const char *name, *state, *message;
  };
  for (const auto& c : {Case{"klingon", "42704", "text search configuration \"klingon\" does not exist"},
                        Case{"\"English\"", "42704", "text search configuration \"English\" does not exist"},
                        Case{"public.english", "42704", "text search configuration \"public.english\" does not exist"},
                        Case{"", "42602", "invalid name syntax"}, Case{"a b", "42602", "invalid name syntax"}}) {
    INFO(c.name);
    auto r = is(c.name);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().state.view() == c.state);
    CHECK(r.error().message == c.message);
  }
  CHECK(ts::weight_of("A") == 'A');
  CHECK(ts::weight_of("Bcd") == 'B');
  CHECK(ts::weight_of("") == '\0');
  CHECK(ts::weight_of("\\103") == 'C');
}

TEST_CASE("tsearch: an error is PostgreSQL's, a value with its SQLSTATE", "[sql][tsearch]") {
  auto failure = [](const std::expected<std::string, ts::Failure>& r) -> std::pair<std::string, std::string> {
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().why == Why::Error);
    return {std::string{r.error().state.view()}, r.error().message};
  };
  using Error = std::pair<std::string, std::string>;
  constexpr auto kSimple = ts::Config::Simple;
  CHECK(failure(ts::vector(VectorFrom::Text, kSimple, "a:", Form::Text)) == Error{"42601", "syntax error in tsvector: \"a:\""});
  CHECK(failure(ts::query(QueryFrom::Text, kSimple, "a &", Form::Text)) == Error{"42601", "no operand in tsquery: \"a &\""});
  CHECK(failure(ts::query(QueryFrom::To, kSimple, "a b", Form::Text)) == Error{"42601", "syntax error in tsquery: \"a b\""});
  CHECK(failure(ts::vector(VectorFrom::Text, kSimple, std::string(2048, 'x'), Form::Text)).first == "54000");
  CHECK(failure(ts::vector(VectorFrom::Document, kSimple, "caf\xc3", Form::Text)) ==
        Error{"22021", "invalid byte sequence for encoding \"UTF8\": 0xc3"});
  using namespace std::string_view_literals;
  CHECK(failure(ts::vector(VectorFrom::Document, kSimple, "a\0b"sv, Form::Text)).first == "22021");
  // Binary forms no output function writes.
  for (auto damaged : {""sv, "\0\0\0\1"sv, "\0\0\0\1a"sv, "\xff\xff\xff\xff"sv, "\0\0\0\1a\0\0\1"sv}) {
    INFO(hex(damaged));
    CHECK_FALSE(ts::vector(VectorFrom::Binary, kSimple, damaged, Form::Value).has_value());
    CHECK_FALSE(ts::query(QueryFrom::Binary, kSimple, damaged, Form::Value).has_value());
  }
  // PostgreSQL adds up the distances around the word it drops, past what a
  // query's text may hold: refused, so that every value has a text.
  CHECK(search(QueryFrom::To, "cat <8000> the <8000> dog") == "'cat' <16000> 'dog'");
  for (auto far : {"cat <9000> the <9000> dog", "cat <16384> the <16384> dog", "!(a | cat <9000> the <9000> dog)"}) {
    CHECK(failure(ts::query(QueryFrom::To, config("english"), far, Form::Value)) ==
          Error{"22023", "distance in phrase operator must be an integer value between zero and 16384 inclusive"});
  }
}

TEST_CASE("tsearch: a query whose text could not be read back is an error where it is made", "[sql][tsearch]") {
  // tsqueryin takes no more than 32 operators waiting for their operand,
  // and tsqueryout writes no parentheses around a NOT's NOT.
  constexpr auto kSimple = ts::Config::Simple;
  struct Around {
    std::string_view before, after;
    std::size_t deepest;  // the most NOTs PostgreSQL reads back
  };
  for (const auto& [before, after, deepest] : {Around{"", "", 32}, {"x | ", "", 31}, {"x & ", "", 31}, {"x <-> ", "", 31},
                                               {"x | y & z <-> ", "", 29}, {"x | (", ") & y", 31}, {"(", ") | x", 32}, {"x & (y | ", ")", 31},
                                               {"x <-> (", " <-> y)", 32}}) {
    for (std::size_t n = 25; n < 40; ++n) {
      INFO(before << n << " NOTs" << after);
      std::string nested{before};
      for (std::size_t i = 0; i < n; ++i) nested += "!(";
      ((nested += 'a') += std::string(n, ')')) += after;
      auto made = ts::query(QueryFrom::Text, kSimple, nested, Form::Value);
      CHECK(made.has_value() == (n <= deepest));
      if (!made) {
        CHECK(made.error().state.view() == "54000");
        CHECK(made.error().message == "tsquery is too complex");
        continue;
      }
      auto text = ts::query(QueryFrom::Value, kSimple, *made, Form::Text);
      REQUIRE(text.has_value());
      CHECK(ts::query(QueryFrom::Text, kSimple, *text, Form::Value).value_or("") == *made);
    }
  }
  // One an operator makes of others, too.
  const auto deepest = ts::query(QueryFrom::Text, kSimple, std::string(32, '!') + "a", Form::Value).value();
  const auto shallow = ts::query(QueryFrom::Text, kSimple, "b", Form::Value).value();
  CHECK(ts::call(ts::Function::And, {.first = deepest, .second = shallow}).has_value());
  for (const auto& deeper : {ts::call(ts::Function::Not, {.first = deepest}),
                             ts::call(ts::Function::And, {.first = shallow, .second = deepest}),
                             ts::call(ts::Function::Or, {.first = shallow, .second = deepest}),
                             ts::call(ts::Function::Phrase, {.first = shallow, .second = deepest, .number = 1})}) {
    REQUIRE_FALSE(deeper.has_value());
    CHECK(deeper.error().state.view() == "54000");
  }
  // An operator right of its own kind waits for nothing: its text has no parentheses.
  std::string right, flat;
  for (int n = 0; n < 40; ++n) (right += "a & (", flat += "'a' & ");
  CHECK(ts::query(QueryFrom::Text, kSimple, right + "b" + std::string(40, ')'), Form::Text).value_or("") == flat + "'b'");
}

// The words joined by `op`, whose tree is as low as it can be: a sanitizer's
// frames leave no room for a level each.
static auto joined(std::span<const std::string> words, std::string_view op) -> std::string {
  if (words.size() == 1) return words[0];
  const auto half = words.size() / 2;
  return "(" + joined(words.first(half), op) + std::string{op} + joined(words.subspan(half), op) + ")";
}

TEST_CASE("tsearch: a query too large for its operands' offsets is an error, its stop words dropped or not", "[sql][tsearch]") {
  // An operand's text starts within the first megabyte of a query's texts,
  // which hold them as written: the last one's does here. Laid out again
  // without a stop word they are in the order of the operands, the first
  // word's last, and that one starts a byte past the megabyte.
  constexpr std::size_t kMost = std::size_t{1} << 20;
  std::vector<std::string> many;
  std::size_t taken = 0;
  for (int n = 0; taken + 2000 < kMost; ++n) {
    many.push_back("w" + std::to_string(100'000 + n) + std::string(1993, 'x'));
    taken += many.back().size() + 1;
  }
  many.emplace_back(kMost - taken - 1, 'y');
  const auto words = " & " + joined(many, " & ");
  const auto english = config("english");
  auto whole = ts::query(QueryFrom::To, english, "foxes" + words, Form::Text);
  REQUIRE(whole.has_value());
  CHECK(whole->starts_with("'fox' & 'w100000x"));
  CHECK(whole->ends_with("yy'"));
  for (auto form : {Form::Value, Form::Text}) {
    auto cleaned = ts::query(QueryFrom::To, english, "foxes & the" + words, form);
    REQUIRE_FALSE(cleaned.has_value());
    CHECK(cleaned.error().state.view() == "54000");
    CHECK(cleaned.error().message == "tsquery is too large");
  }
}

TEST_CASE("tsearch: a query nested past its thread's stack is an error, whatever the stack's size", "[sql][tsearch]") {
  struct Nested {
    std::expected<std::string, ts::Failure> deep{}, shallow{};
  };
  constexpr auto kNest = [](void* out) -> void* {
    auto nested = [](std::size_t levels) {
      return ts::query(QueryFrom::Text, ts::Config::Simple, std::string(levels, '(') + "a" + std::string(levels, ')'), Form::Text);
    };
    *static_cast<Nested*>(out) = {nested(50'000), nested(50)};
    return nullptr;
  };
  for (std::size_t kilobytes : {512u, 1024u, 8192u}) {
    INFO(kilobytes);
    Nested out;
    pthread_attr_t attributes;
    REQUIRE(pthread_attr_init(&attributes) == 0);
    REQUIRE(pthread_attr_setstacksize(&attributes, kilobytes << 10) == 0);
    pthread_t thread;
    REQUIRE(pthread_create(&thread, &attributes, kNest, &out) == 0);
    REQUIRE(pthread_join(thread, nullptr) == 0);
    pthread_attr_destroy(&attributes);
    REQUIRE_FALSE(out.deep.has_value());
    CHECK(out.deep.error().state.view() == "54001");
    CHECK(out.deep.error().message == "stack depth limit exceeded");
    CHECK(out.shallow == "'a'");
  }
}

// A sanitizer's own mappings leave no address space to limit, and its malloc
// is no other's to replace.
#if defined(__GLIBC__) && !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && !__has_feature(memory_sanitizer)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreserved-identifier"  // glibc's own name for its malloc
extern "C" void* __libc_malloc(std::size_t);

namespace {
// TLS: scratch — the calls of malloc this thread makes before one is refused; negative: none is.
thread_local long g_mallocs_until_refused = -1;
}  // namespace

// This binary's malloc: libpg_query's runtime allocates with it.
extern "C" void* malloc(std::size_t size) noexcept {
  if (g_mallocs_until_refused >= 0 && g_mallocs_until_refused-- == 0) return nullptr;
  return __libc_malloc(size);
}
#pragma clang diagnostic pop

namespace {

// The exit status of a child process that runs `run`, or -1 for one that
// ended in any other way.
template <typename Run>
auto in_a_child(Run&& run) -> int {
  const auto child = fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    close(STDERR_FILENO);  // PostgreSQL's allocator writes its use there
    _exit(run());
  }
  auto status = -1;
  REQUIRE(waitpid(child, &status, 0) == child);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

}  // namespace

TEST_CASE("tsearch: memory the system refuses is std::bad_alloc, not the statement's bound", "[sql][tsearch]") {
  const std::string text(64u << 20, 'x');
  const auto short_of_a_copy = [&] {
    // The child's address space, and 16 MB: less than a copy of the text.
    std::size_t pages = 0;
    std::ifstream{"/proc/self/statm"} >> pages;
    const rlimit limit{.rlim_cur = pages * static_cast<std::size_t>(sysconf(_SC_PAGESIZE)) + (16u << 20), .rlim_max = RLIM_INFINITY};
    if (setrlimit(RLIMIT_AS, &limit) != 0) return 2;
    try {
      (void)ts::vector(VectorFrom::Document, ts::Config::Simple, text, Form::Text, {.max_bytes = 1u << 30});
    } catch (const std::bad_alloc&) {
      return 0;
    }
    return 3;
  };
  CHECK(in_a_child(short_of_a_copy) == 0);
}

TEST_CASE("tsearch: any one allocation refused is std::bad_alloc, or no matter to the result", "[sql][tsearch]") {
  std::string words;
  for (int i = 0; i < 20'000; ++i) words += "w" + std::to_string(i) + " ";
  // An error quotes its text, so it is copied from one allocation to another.
  const std::string malformed = "a " + std::string(100'000, 'x');
  const std::function<std::string()> calls[]{
      [&] { return ts::vector(VectorFrom::Document, config("english"), words, Form::Text).value_or("error"); },
      [&] { return ts::vector(VectorFrom::Text, config("english"), words, Form::Binary).value_or("error"); },
      [&] { return ts::query(QueryFrom::Web, config("english"), "fat -rats \"big dog\"", Form::Value).value_or("error"); },
      [&] {
        auto r = ts::query(QueryFrom::Text, config("english"), malformed, Form::Value);
        return r ? "a query" : r.error().message;
      },
  };
  for (const auto& call : calls) {
    const auto refusing_each = [&] {
      const auto whole = call();
      for (long before = 0;; ++before) {
        g_mallocs_until_refused = before;
        std::string given;
        auto refused = false;
        try {
          given = call();
        } catch (const std::bad_alloc&) {
          refused = true;
        }
        const auto none_was = g_mallocs_until_refused >= 0;
        g_mallocs_until_refused = -1;
        if (!refused && given != whole) return 2;
        if (none_was) return refused || before == 0 ? 3 : 0;
      }
    };
    CHECK(in_a_child(refusing_each) == 0);
  }
}
#endif

TEST_CASE("tsearch: a notice is the innermost Scope's, once", "[sql][tsearch]") {
  auto stop_words = [] { (void)ts::query(QueryFrom::Web, config("english"), "the", Form::Text); };
  stop_words();  // no scope: dropped
  ts::Scope outer{{}};
  stop_words();
  {
    ts::Scope inner{{}};
    (void)ts::query(QueryFrom::Text, ts::Config::Simple, "", Form::Text);
    auto notices = inner.take_notices();
    REQUIRE(notices.size() == 1);
    CHECK(notices[0].message == "text-search query doesn't contain lexemes: \"\"");
    CHECK(inner.take_notices().empty());
  }
  stop_words();
  auto notices = outer.take_notices();
  REQUIRE(notices.size() == 1);
  CHECK(notices[0].sqlstate == "00000");
  CHECK(notices[0].message == "text-search query contains only stop words or doesn't contain lexemes, ignored");
  // A word past MAXSTRLEN is left out, and says so.
  CHECK(document("simple", "a " + std::string(2048, 'x')) == "'a':1");
  notices = outer.take_notices();
  REQUIRE(notices.size() == 1);
  CHECK(notices[0].sqlstate == "54000");
  CHECK(notices[0].message == "word is too long to be indexed");
  CHECK(notices[0].detail == "Words longer than 2047 characters are ignored.");
}

TEST_CASE("tsearch: a Scope keeps the first 64 KB of notices, however many different ones are raised", "[sql][tsearch]") {
  ts::Scope scope{{}};
  for (std::size_t blanks = 1; blanks < 1000; ++blanks) {
    (void)ts::query(QueryFrom::Text, ts::Config::Simple, std::string(blanks, ' '), Form::Text);
  }
  auto notices = scope.take_notices();
  REQUIRE(notices.size() > 100);
  std::size_t held = 0;
  for (std::size_t i = 0; i < notices.size(); ++i) {
    CHECK(notices[i].message == "text-search query doesn't contain lexemes: \"" + std::string(i + 1, ' ') + "\"");
    held += notices[i].message.size();
  }
  CHECK(held < 66'000);
  // Taken, there is room again.
  (void)ts::query(QueryFrom::Text, ts::Config::Simple, "", Form::Text);
  CHECK(scope.take_notices().size() == 1);
}

TEST_CASE("tsearch: a call stops at its memory, its cancel flag and its deadline", "[sql][tsearch]") {
  std::string words;
  for (int i = 0; i < 20'000; ++i) words += "w" + std::to_string(i) + " ";
  auto whole = document("simple", words);

  // Every bound gives the whole result or a refusal that names it.
  auto refused = 0;
  std::uint64_t max = 1;
  for (;; max *= 2) {
    auto r = ts::vector(VectorFrom::Document, ts::Config::Simple, words, Form::Text, {.max_bytes = max});
    if (r) {
      CHECK(*r == whole);
      break;
    }
    REQUIRE(r.error().why == Why::Memory);
    CHECK(r.error().state.view() == "54000");
    ++refused;
  }
  CHECK(refused > 10);
  // `grow` is asked for more, and may refuse.
  struct Ledger {
    std::uint64_t granted{0}, most{0};
    static auto grow(void* self, std::uint64_t wanted) noexcept -> std::uint64_t {
      auto& l = *static_cast<Ledger*>(self);
      if (wanted <= l.most) l.granted = wanted;
      return l.granted;
    }
  };
  Ledger roomy{.most = max}, tight{.most = max / 8};
  auto grown = ts::vector(VectorFrom::Document, ts::Config::Simple, words, Form::Text, {.grow = &Ledger::grow, .arg = &roomy});
  CHECK(grown.value_or("") == whole);
  CHECK(roomy.granted >= whole.size());
  auto stopped = ts::vector(VectorFrom::Document, ts::Config::Simple, words, Form::Text, {.grow = &Ledger::grow, .arg = &tight});
  REQUIRE_FALSE(stopped.has_value());
  CHECK(stopped.error().why == Why::Memory);

  auto slow = slow_document(1'000'000);
  std::uint8_t cancel = 1;
  auto cancelled = ts::vector(VectorFrom::Document, ts::Config::Simple, slow, Form::Text, {.cancel = &cancel});
  REQUIRE_FALSE(cancelled.has_value());
  CHECK(cancelled.error().why == Why::Interrupted);
  CHECK(cancelled.error().state.view() == "57014");
  CHECK(cancelled.error().message == "canceling statement due to user request");

  // While it runs, from another thread; its Scope's bounds are its own.
  cancel = 0;
  ts::Scope scope{{.cancel = &cancel}};
  std::jthread other{[&] {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    __atomic_store_n(&cancel, std::uint8_t{1}, __ATOMIC_RELAXED);
  }};
  auto midway = ts::vector(VectorFrom::Document, ts::Config::Simple, slow, Form::Text);
  REQUIRE_FALSE(midway.has_value());
  CHECK(midway.error().why == Why::Interrupted);

  auto soon = std::chrono::steady_clock::now().time_since_epoch() + std::chrono::milliseconds{20};
  auto late = ts::vector(VectorFrom::Document, ts::Config::Simple, slow, Form::Text,
                         {.deadline_ns = static_cast<std::uint64_t>(std::chrono::nanoseconds{soon}.count())});
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().message == "canceling statement due to statement timeout");
}

TEST_CASE("tsearch fuzz property: mutated documents, queries and binary forms give a value that round-trips, or an error",
          "[sql][tsearch]") {
  // A deterministic slice of what fuzz_sql_tsearch runs open-ended.
  std::mt19937_64 rng{933};
  std::vector<std::string> seeds{"The Fat Rats' cheese-cakes at http://example.com/a?b=1 or jane@example.com, 10.5% café <b>x</b>",
                                 "'fat':2A,5 'it''s':1 'x\\\\y':3B", "('fat' | !'cat':*AB) <-> mice & 'a b' <3> c",
                                 "\"fat cats\" or -dogs \"unclosed", "Книги на столе 日本語 e\u0301"};
  for (std::string_view text : {"a:1A,3 'b c':2 d", "x"}) {
    seeds.push_back(ts::vector(VectorFrom::Text, ts::Config::Simple, text, Form::Binary).value_or(""));
  }
  for (std::string_view text : {"a:*B & !c <-> (d | e)", "x"}) {
    seeds.push_back(ts::query(QueryFrom::Text, ts::Config::Simple, text, Form::Binary).value_or(""));
  }
  static constexpr char kRaw[] = "'\\:*&|!()<->-\"0123456789ABab \t\0\x01\x7f\xc3\xa9\xff";
  static constexpr std::string_view kBytes{kRaw, sizeof kRaw - 1};
  auto failures = 0;
  for (const auto& seed : seeds) {
    REQUIRE(tsearch_fuzz::holds(config("english"), seed));
    for (int round = 0; round < 1500; ++round) {
      auto s = seed;
      for (auto edits = 1 + rng() % 4; edits-- > 0;) {
        auto at = rng() % (s.size() + 1);
        switch (rng() % 4) {
          case 0: s.insert(at, 1, kBytes[rng() % kBytes.size()]); break;
          case 1: s.erase(at, 1 + rng() % 3); break;
          case 2: s.insert(at, s.substr(rng() % (s.size() + 1), rng() % 8)); break;
          default:
            if (at < s.size()) s[at] = static_cast<char>(rng() & 0xFF);
            break;
        }
      }
      if (!tsearch_fuzz::holds(static_cast<ts::Config>(1 + rng() % 29), s)) ++failures;
    }
  }
  CHECK(failures == 0);
}
