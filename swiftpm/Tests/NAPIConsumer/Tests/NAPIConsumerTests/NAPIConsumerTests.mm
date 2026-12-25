// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#import <XCTest/XCTest.h>

#include "napi.h"
#include "napi_env.h"
#include "napi_env_quickjs.h"
#include "quickjs/include/quickjs.h"

// The headers above undefine the USE_PRIMJS_NAPI names again; restore them.
#include "primjs_napi_defines.h"

@interface NAPIConsumerTests : XCTestCase
@end

@implementation NAPIConsumerTests

- (void)testRunsScript {
  LEPUSRuntime *runtime = LEPUS_NewRuntime();
  LEPUSContext *context = LEPUS_NewContext(runtime);
  napi_env env = napi_new_env();
  napi_attach_quickjs(env, context);
  {
    Napi::HandleScope scope(env);
    Napi::Value result = Napi::Env(env).RunScript("6 * 7");
    XCTAssertEqual(result.As<Napi::Number>().Int32Value(), 42);
  }
  napi_detach_quickjs(env);
  napi_free_env(env);
  LEPUS_FreeContext(context);
  LEPUS_FreeRuntime(runtime);
}

@end
