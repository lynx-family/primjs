// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

for (const [hour, expected] of [[0, "12:05:00 AM"], [12, "12:05:00 PM"]]) {
  const date = new Date(2024, 0, 15, hour, 5);
  const time = date.toLocaleTimeString("en-US");
  if (time !== expected) throw new Error("Unexpected local time: " + time);
  const dateTime = date.toLocaleString("en-US");
  if (!dateTime.endsWith(expected)) {
    throw new Error("Unexpected local date and time: " + dateTime);
  }
}
