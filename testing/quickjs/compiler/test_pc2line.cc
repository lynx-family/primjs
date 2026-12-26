// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License, Version 2.0, in the LICENSE file.

#include <cstdint>
#include <string>
#include <vector>

#include "gtest/gtest.h"
extern "C" {
#include "quickjs/include/quickjs.h"
}
#include "gc/trace-gc.h"
#include "quickjs/include/quickjs-inner.h"
#ifdef ENABLE_QUICKJS_DEBUGGER
#include "inspector/interface.h"
#endif

namespace {

int64_t LineColumn(uint64_t line, uint64_t column) {
  return static_cast<int64_t>(line | column << LINE_NUMBER_BITS_COUNT |
                              uint64_t{1} << LINE_COLUMN_TYPE_SHIFT);
}

struct Entry {
  uint64_t dpc;
  int64_t value;
};

std::vector<uint8_t> Encode(BOOL compact, int64_t start,
                            const std::vector<Entry>& entries) {
  DynBuf buf;
  dbuf_init(&buf);
  int64_t prev = start;
  for (const Entry& entry : entries) {
    js_pc2line_put(&buf, compact, prev, entry.dpc, entry.value);
    prev = entry.value;
  }
  std::vector<uint8_t> bytes(buf.buf, buf.buf + buf.size);
  dbuf_free(&buf);
  return bytes;
}

// Reads a whole table, or returns false if it is malformed.
bool Decode(BOOL compact, int64_t start, const std::vector<uint8_t>& bytes,
            std::vector<Entry>* entries) {
  const uint8_t* p = bytes.data();
  const uint8_t* end = p + bytes.size();
  int64_t value = start;
  while (p < end) {
    Entry entry;
    int64_t diff;
    if (js_pc2line_next(compact, &p, end, value, &entry.dpc, &diff))
      return false;
    value = static_cast<int64_t>(static_cast<uint64_t>(value) + diff);
    entry.value = value;
    entries->push_back(entry);
  }
  return true;
}

}  // namespace

TEST(Pc2LineCodecTest, BothEncodingsReadBackTheSameEntries) {
  constexpr uint64_t kMaxLine = (uint64_t{1} << LINE_NUMBER_BITS_COUNT) - 1;
  constexpr uint64_t kMaxColumn =
      (uint64_t{1} << (LINE_COLUMN_TYPE_SHIFT - LINE_NUMBER_BITS_COUNT)) - 1;
  const int64_t start = 5;  // debug.line_num, a line without a column
  const std::vector<Entry> entries = {
      {0, LineColumn(5, 10)},
      {3, LineColumn(5, 12)},
      {1, LineColumn(4, 12)},
      {2, LineColumn(5, 0)},
      {83, LineColumn(6, 1)},
      {84, LineColumn(6, 2)},
      {60, LineColumn(6, 1)},
      {1, LineColumn(40, 3)},
      {1, LineColumn(2, 3)},
      {0, 7},
      {2, 6},
      {1, 9},
      {1, LineColumn(9, 4)},
      {1, LineColumn(kMaxLine, kMaxColumn)},
      {300, LineColumn(1, 1)},
      {1, LineColumn(1, 0)},
      {1u << 20, LineColumn(1, 0)},
  };
  for (BOOL compact : {FALSE, TRUE}) {
    SCOPED_TRACE(compact ? "compact" : "legacy");
    std::vector<Entry> decoded;
    ASSERT_TRUE(
        Decode(compact, start, Encode(compact, start, entries), &decoded));
    ASSERT_EQ(decoded.size(), entries.size());
    for (size_t i = 0; i < entries.size(); i++) {
      EXPECT_EQ(decoded[i].dpc, entries[i].dpc) << i;
      EXPECT_EQ(decoded[i].value, entries[i].value) << i;
    }
  }
}

TEST(Pc2LineCodecTest, LookupsFindTheEntryOfEachPc) {
  const std::vector<Entry> entries = {
      {0, LineColumn(5, 10)},
      {3, LineColumn(5, 12)},
      {1, LineColumn(4, 12)},
      {2, LineColumn(5, 0)},
      {83, LineColumn(6, 1)},
      {84, LineColumn(6, 2)},
      {0, 7},
      {2, 6},
      {1, LineColumn(9, 4)},
      {300, LineColumn(1, 1)},
      {1, LineColumn(1, 0)},
  };
  // debug.line_num, where a table starts, is the line of the function.
  for (int start : {1, 5}) {
    for (BOOL compact : {FALSE, TRUE}) {
      SCOPED_TRACE(compact ? "compact" : "legacy");
      std::vector<uint8_t> table = Encode(compact, start, entries);
      LEPUSFunctionBytecode b = {};
      b.has_debug = 1;
      b.pc2line_compact = compact;
      b.debug.line_num = start;
      b.debug.pc2line_buf = table.data();
      b.debug.pc2line_len = static_cast<int>(table.size());
      // An entry gives the position from its pc up to the next entry's.
      uint64_t pc = 0;
      int64_t value = start;
      for (const Entry& entry : entries) {
        if (entry.dpc) {
          EXPECT_EQ(find_line_num(nullptr, &b, pc), value) << pc;
          EXPECT_EQ(find_line_num(nullptr, &b, pc + entry.dpc - 1), value)
              << pc;
        }
        pc += entry.dpc;
        value = entry.value;
      }
      EXPECT_EQ(find_line_num(nullptr, &b, pc), value);
      EXPECT_EQ(find_line_num(nullptr, &b, pc + 1000), value);
    }
  }
}

TEST(Pc2LineCodecTest, LegacyEntriesKeepTheirBytes) {
  // Short entries change the line by -1 to 3 within 50 pcs; others are long.
  const std::vector<Entry> entries = {{2, 4}, {50, 7}, {51, 8}, {0, 4}};
  EXPECT_EQ(Encode(FALSE, 5, entries),
            (std::vector<uint8_t>{11, 255, 0, 51, 2, 0, 0, 7}));
}

TEST(Pc2LineCodecTest, CompactEntriesOfOneLineTakeTwoBytes) {
  std::vector<Entry> entries;
  for (int i = 1; i <= 100; i++) entries.push_back({3, LineColumn(1, i * 7)});
  EXPECT_EQ(Encode(TRUE, 1, entries).size(), 200u);
  EXPECT_GT(Encode(FALSE, 1, entries).size(), 600u);
}

TEST(Pc2LineCodecTest, MalformedTablesAreRejected) {
  std::vector<Entry> entries;
  for (const std::vector<uint8_t>& bytes : std::vector<std::vector<uint8_t>>{
           {254},        // no such op
           {255},        // no such op
           {253, 0x80},  // unterminated pc change
           {1},          // missing column change
           {3, 0x80},    // unterminated line change
           {2, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01},  // column
       }) {
    entries.clear();
    EXPECT_FALSE(Decode(TRUE, LineColumn(1, 1), bytes, &entries))
        << static_cast<int>(bytes[0]);
  }
  EXPECT_FALSE(Decode(FALSE, 1, {0, 0x80}, &entries));
}

// Compiled tables use the compact encoding, and anything that reads or
// exports them must see the positions that the legacy encoding gave.
class Pc2LineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    runtime_ = LEPUS_NewRuntime();
    ASSERT_NE(runtime_, nullptr);
    context_ = LEPUS_NewContext(runtime_);
    ASSERT_NE(context_, nullptr);
    RecordProperty("memory_mode", runtime_->gc_enable ? "gc" : "rc");
  }
  void TearDown() override {
    if (context_) LEPUS_FreeContext(context_);
    if (runtime_) LEPUS_FreeRuntime(runtime_);
  }
  void Release(LEPUSValue value) {
    if (!runtime_->gc_enable) LEPUS_FreeValue(context_, value);
  }
  std::string ToString(LEPUSValueConst value) {
    size_t len = 0;
    const char* text = LEPUS_ToCStringLen(context_, &len, value);
    std::string result = text ? std::string(text, len) : "<null>";
    if (text && !runtime_->gc_enable) LEPUS_FreeCString(context_, text);
    return result;
  }
  LEPUSValue Compile(const std::string& source) {
    LEPUSValue value =
        LEPUS_Eval(context_, source.c_str(), source.size(), "pc2line.js",
                   LEPUS_EVAL_FLAG_COMPILE_ONLY | LEPUS_EVAL_TYPE_GLOBAL);
    EXPECT_FALSE(LEPUS_IsException(value));
    return value;
  }
  std::vector<uint8_t> Write(LEPUSValueConst function) {
    size_t length = 0;
    uint8_t* buf = LEPUS_WriteObject(context_, &length, function,
                                     LEPUS_WRITE_OBJ_BYTECODE);
    if (!buf) return {};
    std::vector<uint8_t> bytes(buf, buf + length);
    if (!runtime_->gc_enable) lepus_free(context_, buf);
    return bytes;
  }
  LEPUSValue Read(const std::vector<uint8_t>& bytes) {
    LEPUSValue value = LEPUS_ReadObject(context_, bytes.data(), bytes.size(),
                                        LEPUS_READ_OBJ_BYTECODE);
    EXPECT_FALSE(LEPUS_IsException(value));
    return value;
  }
  // Runs a compiled script and returns the string value of globalThis.out.
  std::string RunForOut(LEPUSValue function) {
    LEPUSValue result = LEPUS_EvalFunction(context_, function, LEPUS_UNDEFINED);
    if (LEPUS_IsException(result)) {
      LEPUSValue exception = LEPUS_GetException(context_);
      HandleScope scope(context_, &exception, HANDLE_TYPE_LEPUS_VALUE);
      std::string text = "exception: " + ToString(exception);
      Release(exception);
      return text;
    }
    Release(result);
    LEPUSValue global = LEPUS_GetGlobalObject(context_);
    LEPUSValue out = LEPUS_GetPropertyStr(context_, global, "out");
    Release(global);
    HandleScope scope(context_, &out, HANDLE_TYPE_LEPUS_VALUE);
    std::string text = ToString(out);
    Release(out);
    return text;
  }

  static void Collect(LEPUSFunctionBytecode* b,
                      std::vector<LEPUSFunctionBytecode*>* functions) {
    functions->push_back(b);
    for (int i = 0; i < b->cpool_count; i++) {
      if (LEPUS_VALUE_IS_FUNCTION_BYTECODE(b->cpool[i])) {
        Collect(static_cast<LEPUSFunctionBytecode*>(
                    LEPUS_VALUE_GET_PTR(b->cpool[i])),
                functions);
      }
    }
  }
  static std::vector<LEPUSFunctionBytecode*> Functions(LEPUSValueConst value) {
    std::vector<LEPUSFunctionBytecode*> functions;
    Collect(static_cast<LEPUSFunctionBytecode*>(LEPUS_VALUE_GET_PTR(value)),
            &functions);
    return functions;
  }
  // The position of every pc, as error stacks look it up.
  std::vector<int64_t> Positions(LEPUSFunctionBytecode* b) {
    std::vector<int64_t> positions;
    for (int pc = 0; pc <= b->byte_code_len; pc++)
      positions.push_back(find_line_num(context_, b, pc));
    return positions;
  }
  static std::vector<uint8_t> Table(const LEPUSFunctionBytecode* b) {
    return std::vector<uint8_t>(b->debug.pc2line_buf,
                                b->debug.pc2line_buf + b->debug.pc2line_len);
  }

  LEPUSRuntime* runtime_ = nullptr;
  LEPUSContext* context_ = nullptr;
};

namespace {

// One line, as minifiers write it, and lines that the positions move back to.
const char kScript[] =
    "function f(o){return o.a.b}function g(a){return a.map(function(x){"
    "return f(x)})}try{g([{a:{b:1}},{}])}catch(e){globalThis.out=e.stack}\n"
    "function h(o) {\n"
    "  return o\n"
    "    .a\n"
    "    .b(\n"
    "      o.c,\n"
    "      o.d);\n"
    "}\n"
    "try { h({ a: {} }); } catch (e) { globalThis.out += e.stack; }\n";

}  // namespace

TEST_F(Pc2LineTest, SourceCompilesUseCompactTables) {
  LEPUSValue script = Compile(kScript);
  HandleScope scope(context_, &script, HANDLE_TYPE_LEPUS_VALUE);
  size_t compact_size = 0, legacy_size = 0;
  for (LEPUSFunctionBytecode* b : Functions(script)) {
    ASSERT_TRUE(b->has_debug);
    ASSERT_GT(b->debug.pc2line_len, 0);
    EXPECT_TRUE(b->pc2line_compact);
    const std::vector<int64_t> positions = Positions(b);
    const std::vector<uint8_t> compact = Table(b);
    compact_size += compact.size();

    ASSERT_EQ(js_pc2line_set_encoding(context_, b, FALSE), 0);
    EXPECT_FALSE(b->pc2line_compact);
    EXPECT_EQ(Positions(b), positions);
    legacy_size += b->debug.pc2line_len;

    ASSERT_EQ(js_pc2line_set_encoding(context_, b, TRUE), 0);
    EXPECT_TRUE(b->pc2line_compact);
    EXPECT_EQ(Table(b), compact);
  }
  EXPECT_LT(compact_size, legacy_size);
  Release(script);
}

TEST_F(Pc2LineTest, SerializedBytecodeKeepsTheLegacyEncoding) {
  LEPUSValue script = Compile(kScript);
  HandleScope scope(context_, &script, HANDLE_TYPE_LEPUS_VALUE);
  const std::vector<uint8_t> bytes = Write(script);
  ASSERT_FALSE(bytes.empty());
  LEPUSValue copy = Read(bytes);
  HandleScope copy_scope(context_, &copy, HANDLE_TYPE_LEPUS_VALUE);

  std::vector<LEPUSFunctionBytecode*> compiled = Functions(script);
  std::vector<LEPUSFunctionBytecode*> read = Functions(copy);
  ASSERT_EQ(read.size(), compiled.size());
  for (size_t i = 0; i < read.size(); i++) {
    EXPECT_FALSE(read[i]->pc2line_compact);
    EXPECT_EQ(Positions(read[i]), Positions(compiled[i]));
    DynBuf legacy;
    dbuf_init(&legacy);
    ASSERT_EQ(js_pc2line_transcode(compiled[i], FALSE, &legacy), 0);
    EXPECT_EQ(Table(read[i]),
              std::vector<uint8_t>(legacy.buf, legacy.buf + legacy.size));
    dbuf_free(&legacy);
  }
  Release(copy);
  Release(script);
}

TEST_F(Pc2LineTest, StacksMatchAfterSerialization) {
  LEPUSValue script = Compile(kScript);
  HandleScope scope(context_, &script, HANDLE_TYPE_LEPUS_VALUE);
  const std::vector<uint8_t> bytes = Write(script);
  const std::string compiled = RunForOut(LEPUS_DupValue(context_, script));
  EXPECT_NE(compiled.find("at f (pc2line.js:1:26)"), std::string::npos)
      << compiled;
  EXPECT_NE(compiled.find("at h (pc2line.js:"), std::string::npos) << compiled;
  EXPECT_EQ(RunForOut(Read(bytes)), compiled);
  Release(script);
}

#ifdef ENABLE_QUICKJS_DEBUGGER
TEST_F(Pc2LineTest, ExportedTablesUseTheLegacyEncoding) {
  LEPUSValue script = Compile(kScript);
  HandleScope scope(context_, &script, HANDLE_TYPE_LEPUS_VALUE);
  for (LEPUSFunctionBytecode* b : Functions(script)) {
    const std::vector<int64_t> positions = Positions(b);
    size_t count = 0;
    int64_t* lines = GetFunctionLineNums(context_, b, &count);
    ASSERT_NE(lines, nullptr);
    const std::vector<int64_t> line_nums(lines, lines + count);
    if (!runtime_->gc_enable) lepus_free(context_, lines);
    DynBuf legacy;
    dbuf_init(&legacy);
    ASSERT_EQ(js_pc2line_transcode(b, FALSE, &legacy), 0);
    const std::vector<uint8_t> expected(legacy.buf, legacy.buf + legacy.size);
    dbuf_free(&legacy);

    const int len = GetFunctionDebugPC2LineLen(context_, b);
    const uint8_t* buf = GetFunctionDebugPC2LineBuf(context_, b);
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(std::vector<uint8_t>(buf, buf + len), expected);
    EXPECT_FALSE(b->pc2line_compact);
    EXPECT_EQ(Positions(b), positions);
    lines = GetFunctionLineNums(context_, b, &count);
    ASSERT_NE(lines, nullptr);
    EXPECT_EQ(std::vector<int64_t>(lines, lines + count), line_nums);
    if (!runtime_->gc_enable) lepus_free(context_, lines);
  }
  Release(script);
}
#endif
