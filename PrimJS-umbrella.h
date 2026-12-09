// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Umbrella header of the PrimJS Clang module. C, Objective-C and Swift build
// the module, so it may only pull in headers that compile as C.
#ifndef PRIMJS_UMBRELLA_H_
#define PRIMJS_UMBRELLA_H_

// The C++ headers next to this file stay out of the module on purpose.
#pragma clang diagnostic ignored "-Wincomplete-umbrella"

// Framework layout first, then the header_dir layout of static libraries.
#if __has_include(<PrimJS/quickjs.h>)
#include <PrimJS/quickjs.h>
#elif __has_include("quickjs/include/quickjs.h")
#include "quickjs/include/quickjs.h"
#endif

#endif  // PRIMJS_UMBRELLA_H_
