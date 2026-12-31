// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_COMMON_WASM_UTILS_H_
#define SRC_WASM_COMMON_WASM_UTILS_H_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "wasm_log.h"

#if defined(WASM_DEBUG) && defined(JS_ENGINE_QJS)
#define GET_REFCOUNT(v, msg)                                                 \
  do {                                                                       \
    if (LEPUS_VALUE_HAS_REF_COUNT(v)) {                                      \
      LEPUSRefCountHeader* p = (LEPUSRefCountHeader*)LEPUS_VALUE_GET_PTR(v); \
      WLOGI("%s's `" #v "` refcount is %d; " #msg, __func__, p->ref_count);  \
    } else {                                                                 \
      WLOGI("QJS Refcount is not available; %s", msg);                       \
    }                                                                        \
  } while (0);
#else
#define GET_REFCOUNT(v, msg) ((void)0);
#endif

#if defined(__GNUC__) || defined(__clang__)
#define wasm_likely(x) __builtin_expect(!!(x), 1)
#define wasm_unlikely(x) __builtin_expect(!!(x), 0)
#else
#define wasm_likely(x) (x)
#define wasm_unlikely(x) (x)
#endif

// WASM_MINSIZE is for setup and error paths. It leaves inlining to the
// compiler, as most of them have a single caller. WASM_NOINLINE is for the few
// that LTO would otherwise copy into several callers, or into code built for
// speed.
#if defined(__clang__)
#define WASM_MINSIZE __attribute__((minsize, cold))
#define WASM_MINSIZE_HOT __attribute__((minsize))
#elif defined(__GNUC__)
#define WASM_MINSIZE __attribute__((optimize("Os"), cold))
#define WASM_MINSIZE_HOT __attribute__((optimize("Os")))
#else
#define WASM_MINSIZE
#define WASM_MINSIZE_HOT
#endif

#if defined(__GNUC__) || defined(__clang__)
#define WASM_NOINLINE __attribute__((noinline))
#else
#define WASM_NOINLINE
#endif

#define FORCE_INLINE inline __attribute__((always_inline))

#ifndef WASM_CHECK
#if defined(WASM_DEBUG)
#define WASM_CHECK(condition)                                               \
  do {                                                                      \
    if (wasm_likely(condition)) {                                           \
      ;                                                                     \
    } else {                                                                \
      WLOGE("WASM_CHECK %s:%d failed: %s", __FILE__, __LINE__, #condition); \
      assert(condition);                                                    \
    }                                                                       \
  } while (false);
#else
#define WASM_CHECK(condition)                                          \
  do {                                                                 \
    if (wasm_unlikely(!(condition))) WLOGE("WASM_CHECK:%d", __LINE__); \
  } while (false);
#endif
#endif

#ifndef WASM_DCHECK
#if defined(WASM_DEBUG)
#define WASM_DCHECK(condition) WASM_CHECK(condition)
#else
#define WASM_DCHECK(condition) ((void)0);
#endif
#endif

#define OWNER    /* owner of this pointer */
#define BORROWER /* on-owner of this pointer */

namespace primjs::wasm {

bool DecodeBase64(const uint8_t* src, size_t len, uint8_t** out_data,
                  size_t* out_len);

// Wire bytes of one BufferSource or base64 argument. `data` borrows from the
// JS source unless `owned` holds the decoded copy.
struct WireBytes {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint8_t* owned = nullptr;

  WireBytes() = default;
  ~WireBytes() { std::free(owned); }
  WireBytes(const WireBytes&) = delete;
  WireBytes& operator=(const WireBytes&) = delete;
};

// Decides which reads of missing WebAssembly properties to report. Each name is
// reported once per registration, up to a fixed number of names.
struct UnsupportedApiTracker {
  static constexpr size_t kCapacity = 16;
  // Fits the message for a name of kMaxNameBytes, the rest of which is cut.
  static constexpr size_t kMessageSize = 160;
  static constexpr size_t kMaxNameBytes = 64;

  uint64_t hashes[kCapacity] = {};
  uint8_t count = 0;
  // Set while a console hook runs, which may itself read missing properties.
  bool in_console = false;

  // `name` is a string key found neither on the namespace, or its `Module`, nor
  // on the prototype chain. Returns whether it is news, and has therefore been
  // logged natively, with the text for the console in `message`. Keys that
  // hosts and the language probe on arbitrary objects do not count.
  WASM_MINSIZE bool RecordAndLogNative(bool on_module, const char* name,
                                       char (&message)[kMessageSize]) {
    static constexpr char kPrefix[] =
        "[WebAssembly] Unsupported API: WebAssembly.";
    static constexpr char kModule[] = "Module.";
    static constexpr char kSuffix[] = " is not supported by this runtime.";
    static_assert(sizeof(kPrefix) + sizeof(kModule) + kMaxNameBytes +
                      sizeof(kSuffix) <=
                  kMessageSize);
    if (in_console || count >= kCapacity || name[0] == '\0' || name[0] == '_' ||
        std::strcmp(name, "then") == 0 || std::strcmp(name, "toJSON") == 0) {
      return false;
    }
    // FNV-1a, from a different basis for each of the two objects.
    uint64_t hash = 0xcbf29ce484222325ULL + on_module;
    size_t size = 0;
    for (; name[size]; ++size) {
      hash = (hash ^ static_cast<uint8_t>(name[size])) * 0x100000001b3ULL;
    }
    for (size_t i = 0; i < count; ++i) {
      if (hashes[i] == hash) return false;
    }
    hashes[count++] = hash;
    if (size > kMaxNameBytes) {
      size = kMaxNameBytes;
      // Cut in front of a UTF-8 character, not inside it.
      while (size > 0 && (name[size] & 0xC0) == 0x80) --size;
    }
    char* end = message;
    const auto append = [&end](const char* text, size_t length) {
      std::memcpy(end, text, length);
      end += length;
    };
    append(kPrefix, sizeof(kPrefix) - 1);
    if (on_module) append(kModule, sizeof(kModule) - 1);
    append(name, size);
    append(kSuffix, sizeof(kSuffix));
    WLOGE("%s", message);
    return true;
  }
};

}  // namespace primjs::wasm

#endif  // SRC_WASM_COMMON_WASM_UTILS_H_
