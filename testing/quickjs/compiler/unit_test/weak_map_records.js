// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Each WeakMap entry links a record into its key's weak reference list. These
// cases mix maps that die, grow, or delete entries with keys that are shared
// by many maps or die first, and check every surviving entry after a GC.

function check(condition, message) {
  if (!condition) throw new Error(message);
}

function testSharedKeysAcrossDeadMaps() {
  const keys = [];
  for (let i = 0; i < 64; i++) keys.push({i});
  const live = [];
  for (let j = 0; j < 200; j++) {
    // Growing to 64 entries rebuilds the table several times.
    const map = new WeakMap();
    for (let i = 0; i < keys.length; i++) map.set(keys[i], i + j);
    if (j % 10 === 0) live.push([map, j]);
  }
  gc();
  for (const [map, j] of live) {
    for (let i = 0; i < keys.length; i++) {
      check(map.get(keys[i]) === i + j, `map ${j} lost key ${i}`);
    }
  }
  for (const [map] of live) {
    for (let i = 0; i < keys.length; i += 2) {
      check(map.delete(keys[i]), `delete of key ${i} failed`);
    }
  }
  gc();
  for (const [map, j] of live) {
    for (let i = 0; i < keys.length; i++) {
      check(map.has(keys[i]) === (i % 2 === 1), `map ${j} key ${i} state`);
    }
  }
}

function testKeysDieWhileMapsLive() {
  const maps = [new WeakMap(), new WeakMap(), new WeakMap()];
  (function() {
    for (let i = 0; i < 100; i++) {
      const key = {i};
      for (const map of maps) map.set(key, i);
    }
  })();
  gc();
  const keys = [];
  for (let i = 0; i < 100; i++) {
    const key = {i};
    keys.push(key);
    for (const map of maps) map.set(key, -i);
  }
  gc();
  for (const map of maps) {
    for (let i = 0; i < keys.length; i++) {
      check(map.get(keys[i]) === -i, `key ${i} lost after other keys died`);
    }
  }
}

function testMixedRecordsOnOneKey() {
  const key = {};
  const maps = [];
  const refs = [];
  const registry = new FinalizationRegistry(() => {});
  const tokens = [];
  for (let i = 0; i < 20; i++) {
    const map = new WeakMap();
    map.set(key, i);
    maps.push(map);
    refs.push(new WeakRef(key));
    const token = {};
    registry.register(key, i, token);
    tokens.push(token);
  }
  maps.length = 10;
  refs.length = 10;
  for (let i = 0; i < 20; i += 2) registry.unregister(tokens[i]);
  gc();
  for (let i = 0; i < 10; i++) {
    check(maps[i].get(key) === i, `map ${i} lost the key`);
    check(refs[i].deref() === key, `WeakRef ${i} lost the key`);
  }
  for (let i = 0; i < 10; i += 3) check(maps[i].delete(key), `delete ${i}`);
  for (let i = 1; i < 20; i += 2) registry.unregister(tokens[i]);
  gc();
  for (let i = 0; i < 10; i++) {
    check(maps[i].has(key) === (i % 3 !== 0), `map ${i} state after delete`);
  }
}

// An entry is an ephemeron: its value is reachable only while its key is
// reachable from elsewhere, so a value that refers back to its key, as lowered
// private fields do, must not keep the entry alive.
function testValueReferringToKeyIsCollected() {
  const map = new WeakMap();
  const refs = [];
  (function() {
    for (let i = 0; i < 100; i++) {
      const key = {i};
      map.set(key, () => key);
      refs.push(new WeakRef(key));
    }
  })();
  gc();
  check(refs.every(ref => ref.deref() === undefined), 'value kept its key');
}

// Keys reachable only from the values of other entries keep their own
// values, whichever of two maps is reached first.
function testKeysReachedThroughValuesKeepTheirValues() {
  const maps = [new WeakMap(), new WeakMap()];
  const root = {};
  (function() {
    let key = root;
    for (let i = 0; i < 50; i++) {
      const next = {};
      maps[i % 2].set(key, {next, payload: [i]});
      key = next;
    }
  })();
  gc();
  let key = root;
  for (let i = 0; i < 50; i++) {
    const value = maps[i % 2].get(key);
    check(value && value.payload[0] === i, `entry ${i} lost`);
    key = value.next;
  }
}

// Lowered private fields chain: each node keys the entry that holds the next
// node. A long chain built tail first must neither recurse without bound nor
// take time quadratic in its length.
function testLongChainInOneMap() {
  const next = new WeakMap();
  let head = null;
  for (let i = 0; i < 50000; i++) {
    const node = {};
    next.set(node, head);
    head = node;
  }
  gc();
  let length = 0;
  for (let node = head; node; node = next.get(node)) length++;
  check(length === 50000, `chain broken at ${length}`);
}

// A key that dies with a FinalizationRegistry holding it is revived by the
// cleanup job after its entry's value was left unmarked. The entry must be
// gone rather than point at a collected value.
function testRevivedKeyDoesNotKeepCollectedValue() {
  const map = new WeakMap();
  const pairs = [];
  for (let i = 0; i < 100; i++) {
    const key = {};
    const value = {i};
    map.set(key, value);
    new FinalizationRegistry(() => {}).register({}, key);
    pairs.push([new WeakRef(key), new WeakRef(value)]);
  }
  gc();
  for (const [keyRef, valueRef] of pairs) {
    const key = keyRef.deref();
    if (key === undefined || !map.has(key)) continue;
    check(valueRef.deref() === map.get(key), 'entry lost its value');
  }
}

testSharedKeysAcrossDeadMaps();
testKeysDieWhileMapsLive();
testMixedRecordsOnOneKey();
testValueReferringToKeyIsCollected();
testKeysReachedThroughValuesKeepTheirValues();
testLongChainInOneMap();
testRevivedKeyDoesNotKeepCollectedValue();
