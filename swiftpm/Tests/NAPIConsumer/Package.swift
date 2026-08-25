// swift-tools-version: 6.1
// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.
//
// A separate package that depends only on the PrimJSNAPI product. The tests of
// the root package link all products together, which would hide a dependency
// missing from PrimJSNAPI.

import PackageDescription

let package = Package(
  name: "NAPIConsumer",
  platforms: [.macOS(.v10_15)],
  dependencies: [
    .package(name: "PrimJS", path: "../../..")
  ],
  targets: [
    .testTarget(
      name: "NAPIConsumerTests",
      dependencies: [
        .product(name: "PrimJSNAPI", package: "PrimJS")
      ],
      cxxSettings: [
        // Users of the Node-API headers must define this themselves.
        .define("ENABLE_CODECACHE"),
        // Makes the headers include primjs_napi_defines.h.
        .define("USE_PRIMJS_NAPI"),
      ],
      linkerSettings: [
        // Only linked implicitly for Swift test targets.
        .linkedFramework("Foundation"),
        .linkedFramework("XCTest"),
      ]
    )
  ],
  cxxLanguageStandard: .gnucxx17
)
