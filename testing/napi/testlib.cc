#include "testlib.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <future>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "napi/adapter/js_native_api_adapter.h"

#ifdef __has_feature
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define NAPI_TEST_ASAN 1
#endif
#endif

using namespace Napi;

class NAPITest : public test::NAPITestBase {};
TEST_P(NAPITest, RuntimeTest) {
  HandleScope hscope(env);

  auto v = env.RunScript("1");
  EXPECT_EQ(v.ToNumber().Int32Value(), 1);

  env.RunScript("x = 1");
  EXPECT_EQ(env.Global().Get("x").ToNumber().Int32Value(), 1);
}

TEST_P(NAPITest, StringTest) {
  HandleScope hscope(env);

  EXPECT_TRUE(checkValue(String::New(env, "foobar", 3), "'foo'"));
  EXPECT_TRUE(checkValue(String::New(env, "foobar"), "'foobar'"));

  EXPECT_EQ(String::New(env, "foobar", 3).Utf16Value(), u"foo");
  EXPECT_EQ(String::New(env, "foobar").Utf16Value(), u"foobar");

  EXPECT_EQ(String::New(env, u"foobar", 3).Utf8Value(), "foo");
  EXPECT_EQ(String::New(env, u"foobar", 6).Utf8Value(), "foobar");

  uint8_t utf8[] = {0xF0, 0x9F, 0x86, 0x97};
  EXPECT_TRUE(
      checkValue(String::New(env, reinterpret_cast<char*>(utf8), sizeof(utf8)),
                 "'\\uD83C\\uDD97'"));

  EXPECT_EQ(eval("'quux'").ToString().Utf8Value(), "quux");
  EXPECT_EQ(eval("'\\u20AC'").ToString().Utf8Value(), "\xe2\x82\xac");
}

TEST_P(NAPITest, PropertyDescriptorTest) {
  HandleScope hscope(env);
  Value res = env.RunScript(
      "(function () {     "
      "var object = {     "
      "  get foo() {      "
      "    return 17      "
      "  },               "
      "  bar: 42          "
      "  };               "
      "return object;})() ");
  Object fooDesc = Object::GetOwnPropertyDescriptor(napi_env(env), res,
                                                    String::New(env, "foo"));

  EXPECT_TRUE(fooDesc.Get("configurable").ToBoolean().Value());
  EXPECT_TRUE(fooDesc.Get("enumerable").ToBoolean().Value());
  EXPECT_TRUE(fooDesc.Get("value").IsUndefined());
  EXPECT_TRUE(fooDesc.Get("writable").IsUndefined());
  EXPECT_TRUE(fooDesc.Get("set").IsUndefined());
  EXPECT_TRUE(fooDesc.Get("get").IsFunction());

  Object barDesc = Object::GetOwnPropertyDescriptor(napi_env(env), res,
                                                    String::New(env, "bar"));
  EXPECT_TRUE(barDesc.Get("configurable").ToBoolean().Value());
  EXPECT_TRUE(barDesc.Get("enumerable").ToBoolean().Value());
  EXPECT_TRUE(barDesc.Get("value").ToNumber().Int32Value() == 42);
  EXPECT_TRUE(barDesc.Get("writable").ToBoolean());
  EXPECT_TRUE(barDesc.Get("set").IsUndefined());
  EXPECT_TRUE(barDesc.Get("get").IsUndefined());
}

TEST_P(NAPITest, ObjectTest) {
  HandleScope hscope(env);

  eval("x = {1:2, '3':4, 5:'six', 'seven':['eight', 'nine']}");
  Object obj = env.Global().Get("x").As<Object>();
  EXPECT_EQ(obj.GetPropertyNames().Length(), 4);
  EXPECT_TRUE(obj.Has("1"));
  EXPECT_TRUE(obj.Has(1));
  EXPECT_TRUE(obj.Has(String::New(env, "1")));

  EXPECT_TRUE(obj.HasOwnProperty("1"));
  EXPECT_TRUE(obj.HasOwnProperty(String::New(env, "1")));

  EXPECT_EQ(obj.Get(Number::New(env, 5)).ToString().Utf8Value(), "six");

  obj.Set("ten", 11);
  EXPECT_EQ(obj.GetPropertyNames().Length(), 5);
  EXPECT_TRUE(eval("x.ten === 11").ToBoolean());

  obj.Set("e_as_float", 2.71f);
  EXPECT_TRUE(eval("Math.abs(x.e_as_float - 2.71) < 0.001").ToBoolean());

  obj.Set("e_as_double", 2.71);
  EXPECT_TRUE(eval("x.e_as_double === 2.71").ToBoolean());

  uint8_t utf8[] = {0xF0, 0x9F, 0x86, 0x97};
  String nonAsciiName =
      String::New(env, reinterpret_cast<char*>(utf8), sizeof(utf8));
  obj.Set(nonAsciiName, "emoji");
  EXPECT_EQ(obj.GetPropertyNames().Length(), 8);
  EXPECT_TRUE(eval("x['\\uD83C\\uDD97'] == 'emoji'").ToBoolean());

  auto seven = obj.Get("seven");
  EXPECT_TRUE(seven.IsArray());

  obj = Object::New(env);
  obj.Set("roses", "red");
  obj["violets"] = "blue";
  auto oprop = Object::New(env);
  obj.Set("oprop", oprop);
  obj["aprop"] = Array::New(env, 1);

  EXPECT_TRUE(function("function (obj) { return "
                       "obj.roses == 'red' && "
                       "obj['violets'] == 'blue' && "
                       "typeof obj.oprop == 'object' && "
                       "Array.isArray(obj.aprop); }")
                  .Call({obj})
                  .ToBoolean());

  obj = function(
            "function () {"
            "  obj = {};"
            "  obj.a = 1;"
            "  Object.defineProperty(obj, 'b', {"
            "    enumerable: false,"
            "    value: 2"
            "  });"
            "  return obj;"
            "}")
            .Call({})
            .As<Object>();

  EXPECT_EQ(obj.Get("a").ToNumber().Int32Value(), 1);
  EXPECT_EQ(obj.Get("b").ToNumber().Int32Value(), 2);

  Array names = obj.GetPropertyNames();
  EXPECT_EQ(names.Length(), 1);
  EXPECT_EQ(names.Get(uint32_t(0)).ToString().Utf8Value(), "a");

  EXPECT_TRUE(obj.Delete("a").FromJust());
}

namespace ObjectWrapTest {

class InstanceData {
 public:
  const static uint64_t KEY = 0xdeadbeef;
  ObjectReference testStaticContextRef;
  std::string s_staticMethodText;
};

Value StaticGetter(const CallbackInfo& info) {
  return info.Env()
      .GetInstanceData<InstanceData>()
      ->testStaticContextRef.Value()
      .Get("value");
}

void StaticSetter(const CallbackInfo& info, const Value& value) {
  info.Env().GetInstanceData<InstanceData>()->testStaticContextRef.Value().Set(
      "value", value);
}

Value TestStaticMethod(const CallbackInfo& info) {
  std::string str = info[0].ToString();
  return String::New(info.Env(), str + " static");
}

Value TestStaticMethodInternal(const CallbackInfo& info) {
  std::string str = info[0].ToString();
  return String::New(info.Env(), str + " static internal");
}

class Test : public ScriptWrappable {
 public:
  Test(const CallbackInfo& info) {
    // Create an own instance property.
    info.This().As<Object>().DefineProperty(PropertyDescriptor::Accessor(
        info.Env(), info.This().As<Object>(), "ownProperty", OwnPropertyGetter,
        OwnPropertySetter, napi_enumerable, this));

    buffer_ = Persistent(Uint8Array::New(info.Env(), 233));
  }

  static void OwnPropertySetter(const CallbackInfo& info, const Value& value) {
    static_cast<Test*>(info.Data())->Setter(info, value);
  }

  static Value OwnPropertyGetter(const CallbackInfo& info) {
    return static_cast<Test*>(info.Data())->Getter(info);
  }

  void Setter(const CallbackInfo& /*info*/, const Value& value) {
    value_ = value.ToString();
  }

  Value Getter(const CallbackInfo& info) {
    return String::New(info.Env(), value_);
  }

  Value TestMethod(const CallbackInfo& info) {
    std::string str = info[0].ToString();
    return String::New(info.Env(), str + " instance");
  }

  Value TestMethodInternal(const CallbackInfo& info) {
    std::string str = info[0].ToString();
    return String::New(info.Env(), str + " instance internal");
  }

  Value ToStringTag(const CallbackInfo& info) {
    return String::From(info.Env(), "TestTag");
  }

  // creates dummy array, returns `([value])[Symbol.iterator]()`
  Value Iterator(const CallbackInfo& info) {
    Array array = Array::New(info.Env());
    array.Set(array.Length(), String::From(info.Env(), value_));
    return array.Get(Symbol::WellKnown(info.Env(), "iterator"))
        .As<Function>()
        .Call(array, {});
  }

  static Value TestStaticMethodT(const CallbackInfo& info) {
    return String::New(
        info.Env(),
        info.Env().GetInstanceData<InstanceData>()->s_staticMethodText);
  }

  static Value TestStaticVoidMethodT(const CallbackInfo& info) {
    info.Env().GetInstanceData<InstanceData>()->s_staticMethodText =
        info[0].ToString();
    return Value();
  }

  static Function Initialize(Env env) {
    using Wrapped = ObjectWrap<Test>;
    Symbol kTestStaticValueInternal =
        Symbol::New(env, "kTestStaticValueInternal");
    Symbol kTestStaticAccessorInternal =
        Symbol::New(env, "kTestStaticAccessorInternal");
    Symbol kTestStaticMethodInternal =
        Symbol::New(env, "kTestStaticMethodInternal");

    Symbol kTestValueInternal = Symbol::New(env, "kTestValueInternal");
    Symbol kTestAccessorInternal = Symbol::New(env, "kTestAccessorInternal");
    Symbol kTestMethodInternal = Symbol::New(env, "kTestMethodInternal");

    return Wrapped::DefineClass(
               env, "Test",
               {
                   // expose symbols for testing
                   Wrapped::StaticValue("kTestStaticValueInternal",
                                        kTestStaticValueInternal),
                   Wrapped::StaticValue("kTestStaticAccessorInternal",
                                        kTestStaticAccessorInternal),
                   Wrapped::StaticValue("kTestStaticMethodInternal",
                                        kTestStaticMethodInternal),
                   Wrapped::StaticValue("kTestValueInternal",
                                        kTestValueInternal),
                   Wrapped::StaticValue("kTestAccessorInternal",
                                        kTestAccessorInternal),

                   Wrapped::StaticValue("kTestMethodInternal",
                                        kTestMethodInternal),

                   // test data
                   Wrapped::StaticValue("testStaticValue",
                                        String::New(env, "value"),
                                        napi_enumerable),
                   Wrapped::StaticValue(kTestStaticValueInternal,
                                        Number::New(env, 5), napi_default),

                   Wrapped::StaticAccessor("testStaticGetter", &StaticGetter,
                                           nullptr, napi_enumerable),
                   Wrapped::StaticAccessor("testStaticSetter", nullptr,
                                           &StaticSetter, napi_default),
                   Wrapped::StaticAccessor("testStaticGetSet", &StaticGetter,
                                           &StaticSetter, napi_enumerable),
                   Wrapped::StaticAccessor(kTestStaticAccessorInternal,
                                           &StaticGetter, &StaticSetter,
                                           napi_enumerable),

                   Wrapped::StaticMethod("testStaticMethod", &TestStaticMethod,
                                         napi_enumerable),
                   Wrapped::StaticMethod(kTestStaticMethodInternal,
                                         &TestStaticMethodInternal,
                                         napi_default),

                   Wrapped::InstanceValue("testValue",
                                          Napi::Boolean::New(env, true),
                                          napi_enumerable),
                   Wrapped::InstanceValue(kTestValueInternal,
                                          Napi::Boolean::New(env, false),
                                          napi_enumerable),

                   Wrapped::InstanceAccessor("testGetter", &Test::Getter,
                                             nullptr, napi_enumerable),
                   Wrapped::InstanceAccessor("testSetter", nullptr,
                                             &Test::Setter, napi_default),
                   Wrapped::InstanceAccessor("testGetSet", &Test::Getter,
                                             &Test::Setter, napi_enumerable),
                   Wrapped::InstanceAccessor(kTestAccessorInternal,
                                             &Test::Getter, &Test::Setter,
                                             napi_enumerable),

                   Wrapped::InstanceMethod("testMethod", &Test::TestMethod,
                                           napi_enumerable),
                   Wrapped::InstanceMethod(kTestMethodInternal,
                                           &Test::TestMethodInternal,
                                           napi_default),

                   // conventions
                   Wrapped::InstanceAccessor(
                       Napi::Symbol::WellKnown(env, "toStringTag"),
                       &Test::ToStringTag, nullptr, napi_enumerable),
                   Wrapped::InstanceMethod(
                       Napi::Symbol::WellKnown(env, "iterator"),
                       &Test::Iterator, napi_default),
               })
        .Get(env);
  }

 private:
  std::string value_;

  Reference<Napi::Uint8Array> buffer_;
};

Function InitObjectWrap(Env env) {
  env.SetInstanceData(
      new InstanceData{.testStaticContextRef = Persistent(Object::New(env))});

  return Test::Initialize(env);
}

}  // namespace ObjectWrapTest

TEST_P(NAPITest, ObjectWrapTest) {
  HandleScope hscope(env);
  Function TestClazz = ObjectWrapTest::InitObjectWrap(env);
  env.Global()["Test"] = TestClazz;
  eval("var error;");

  {
    EXPECT_TRUE(eval("typeof Test === 'function'").ToBoolean());
    EXPECT_TRUE(eval("Test.bind != null").ToBoolean());
    eval("try { Test(); } catch (e) { error = e; }");
    EXPECT_TRUE(eval("error != null").ToBoolean());
    eval("error = undefined;");
    EXPECT_TRUE(eval("new Test().constructor.name === 'Test'").ToBoolean());
  }

  {
    Object obj = TestClazz.New({});
    env.Global()["obj"] = obj;

    {
      // has check
      EXPECT_TRUE(obj.Has("testValue"));
      EXPECT_TRUE(obj.Has("testSetter"));
      EXPECT_TRUE(obj.Has("testGetter"));
      EXPECT_TRUE(obj.Has("testMethod"));
      EXPECT_TRUE(obj.Has(TestClazz.Get("kTestValueInternal")));
      EXPECT_TRUE(obj.Has(TestClazz.Get("kTestAccessorInternal")));
      EXPECT_TRUE(obj.Has(TestClazz.Get("kTestMethodInternal")));
    }

    // value
    {
      EXPECT_TRUE(eval("obj.testValue === true").ToBoolean());
      EXPECT_TRUE(eval("obj[Test.kTestValueInternal] === false").ToBoolean());
    }

    // read-only, write-only
    {
      obj["testSetter"] = "instance getter";
      EXPECT_EQ(obj.Get("testGetter").ToString().Utf8Value(),
                "instance getter");
      eval("obj.testSetter = 'instance getter 2';");
      EXPECT_TRUE(eval("obj.testGetter === 'instance getter 2'").ToBoolean());
    }

    // read write-only
    {
      eval("error = undefined;");
      EXPECT_TRUE(obj.Get("testSetter").IsUndefined());
      eval(
          "'use strict'; try { const read = obj.testSetter; }"
          " catch (e) { error = e; }");
      EXPECT_TRUE(eval("error === undefined").ToBoolean());
      EXPECT_TRUE(eval("obj.testSetter === undefined").ToBoolean());
    }

    // write read-only
    {
      eval("error = undefined;");
      eval(
          "'use strict'; try { obj.testGetter = 'write'; }"
          " catch (e) { error = e; }");
      EXPECT_TRUE(eval("error.name === 'TypeError'").ToBoolean());
    }

    // rw
    {
      obj["testGetSet"] = "instance getset";
      EXPECT_EQ(obj.Get("testGetSet").ToString().Utf8Value(),
                "instance getset");

      eval("'use strict'; obj.testGetSet = 'instance getset 3';");
      EXPECT_TRUE(eval("obj.testGetSet === 'instance getset 3'").ToBoolean());
    }

    // rw symbol
    {
      Symbol sym = TestClazz.Get("kTestAccessorInternal").As<Symbol>();
      EXPECT_TRUE(sym.IsSymbol());

      obj.Set(sym, "instance internal getset");
      EXPECT_EQ(obj.Get(sym).ToString().Utf8Value(),
                "instance internal getset");

      eval(
          "'use strict'; obj[Test.kTestAccessorInternal] = 'instance internal "
          "getset 3';");
      EXPECT_TRUE(eval("obj[Test.kTestAccessorInternal] === 'instance internal "
                       "getset 3'")
                      .ToBoolean());
    }

    // own property
    {
      eval("'use strict'; obj.testSetter = 'own property value';");
      EXPECT_TRUE(
          eval("Object.getOwnPropertyNames(obj).indexOf('ownProperty') >= 0")
              .ToBoolean());
      EXPECT_TRUE(eval("obj.ownProperty === 'own property value'").ToBoolean());

      eval("'use strict'; obj.ownProperty = 'own property value 2';");
      EXPECT_TRUE(
          eval("obj.ownProperty === 'own property value 2'").ToBoolean());
    }

    // test methods
    {
      EXPECT_EQ(obj.Get("testMethod")
                    .As<Function>()
                    .Call(obj, {String::New(env, "method")})
                    .ToString()
                    .Utf8Value(),
                "method instance");
      EXPECT_EQ(obj.Get(TestClazz.Get("kTestMethodInternal"))
                    .As<Function>()
                    .Call(obj, {String::New(env, "method")})
                    .ToString()
                    .Utf8Value(),
                "method instance internal");

      EXPECT_EQ(eval("obj.testMethod('method 2')").ToString().Utf8Value(),
                "method 2 instance");
      EXPECT_EQ(eval("obj[Test.kTestMethodInternal]('method 2')")
                    .ToString()
                    .Utf8Value(),
                "method 2 instance internal");
    }

    // test enumerables
    {
      EXPECT_EQ(eval("Object.keys(obj).length").ToNumber().Uint32Value(), 1);
      EXPECT_TRUE(eval("Object.keys(obj).includes('ownProperty')").ToBoolean());

      eval("var keys = []; for (var key in obj) { keys.push(key); }");
      if (std::get<0>(GetParam()) == "JSC") {
        // JSC always has 'constructor' in keys
        EXPECT_EQ(eval("keys.length").ToNumber().Uint32Value(), 6);
      } else {
        EXPECT_EQ(eval("keys.length").ToNumber().Uint32Value(), 5);
      }
      EXPECT_TRUE(eval("keys.includes('testGetSet')").ToBoolean());
      EXPECT_TRUE(eval("keys.includes('testGetter')").ToBoolean());
      EXPECT_TRUE(eval("keys.includes('testValue')").ToBoolean());
      EXPECT_TRUE(eval("keys.includes('testMethod')").ToBoolean());
      EXPECT_TRUE(eval("keys.includes('ownProperty')").ToBoolean());
    }

    // test @@toStringTag
    {
      // EXPECT_EQ(obj.ToString().Utf8Value(), "[object TestTag]");
      // EXPECT_EQ(eval("'' + obj").ToString().Utf8Value(), "[object
      // TestTag]");
    }

    // test @@iterator
    {
      obj["testSetter"] = "iterator";
      EXPECT_EQ(eval("[...obj].join('')").ToString().Utf8Value(), "iterator");
    }
  }

  // static value
  {
    EXPECT_TRUE(eval("Test.testStaticValue === 'value'").ToBoolean());
    EXPECT_TRUE(eval("Test[Test.kTestStaticValueInternal] === 5").ToBoolean());
  }

  // static read-only, write-only
  {
    TestClazz["testStaticSetter"] = "static getter";
    EXPECT_EQ(TestClazz.Get("testStaticGetter").ToString().Utf8Value(),
              "static getter");
    eval("Test.testStaticSetter = 'static getter 2';");
    EXPECT_TRUE(
        eval("Test.testStaticGetter === 'static getter 2'").ToBoolean());
  }

  // static read write-only
  {
    eval("error = undefined;");
    EXPECT_TRUE(TestClazz.Get("testStaticSetter").IsUndefined());
    eval(
        "'use strict'; try { const read = Test.testStaticSetter; }"
        " catch (e) { error = e; }");
    EXPECT_TRUE(eval("error === undefined").ToBoolean());
    EXPECT_TRUE(eval("Test.testStaticSetter === undefined").ToBoolean());
  }

  // static write read-only
  {
    eval("error = undefined;");
    eval(
        "'use strict'; try { Test.testStaticGetter = 'write'; }"
        " catch (e) { error = e; }");
    EXPECT_TRUE(eval("error.name === 'TypeError'").ToBoolean());
  }

  // static rw
  {
    TestClazz["testStaticGetSet"] = "static getset";
    EXPECT_EQ(TestClazz.Get("testStaticGetSet").ToString().Utf8Value(),
              "static getset");

    eval("'use strict'; Test.testStaticGetSet = 'static getset 3';");
    EXPECT_TRUE(
        eval("Test.testStaticGetSet === 'static getset 3'").ToBoolean());
  }

  // static rw symbol
  {
    Symbol sym = TestClazz.Get("kTestStaticAccessorInternal").As<Symbol>();
    EXPECT_TRUE(sym.IsSymbol());

    TestClazz.Set(sym, "static internal getset");
    EXPECT_EQ(TestClazz.Get(sym).ToString().Utf8Value(),
              "static internal getset");

    eval(
        "'use strict'; Test[Test.kTestStaticAccessorInternal] = 'static "
        "internal "
        "getset 3';");
    EXPECT_TRUE(eval("Test[Test.kTestStaticAccessorInternal] === 'static "
                     "internal getset 3'")
                    .ToBoolean());
  }

  // test static methods
  {
    EXPECT_EQ(TestClazz.Get("testStaticMethod")
                  .As<Function>()
                  .Call(TestClazz, {String::New(env, "method")})
                  .ToString()
                  .Utf8Value(),
              "method static");
    EXPECT_EQ(TestClazz.Get(TestClazz.Get("kTestStaticMethodInternal"))
                  .As<Function>()
                  .Call(TestClazz, {String::New(env, "method")})
                  .ToString()
                  .Utf8Value(),
              "method static internal");

    EXPECT_EQ(eval("Test.testStaticMethod('method 2')").ToString().Utf8Value(),
              "method 2 static");
    EXPECT_EQ(eval("Test[Test.kTestStaticMethodInternal]('method 2')")
                  .ToString()
                  .Utf8Value(),
              "method 2 static internal");
  }

  // test static enumerables
  {
    EXPECT_EQ(
        eval("Object.keys(Test)").ToString().Utf8Value(),
        "testStaticValue,testStaticGetter,testStaticGetSet,testStaticMethod");

    eval("var keys = []; for (var key in Test) { keys.push(key); }");
    EXPECT_EQ(
        eval("keys").ToString().Utf8Value(),
        "testStaticValue,testStaticGetter,testStaticGetSet,testStaticMethod");
  }

  EXPECT_TRUE(eval("Test.prototype.testMethod").IsFunction());
}

TEST_P(NAPITest, AllPropertyNamesKeepsPrototypeTrapException) {
  if (std::get<0>(GetParam()) == "JSC") {
    GTEST_SKIP() << "JSObjectGetPrototype cannot report trap exceptions";
  }
  HandleScope hscope(env);
  // A numeric key is converted to a freshly allocated string rather than a
  // shared atom string, so leak checkers catch keys left unreleased.
  Value proxy = eval(R"(new Proxy({0: 1}, {
    getPrototypeOf: function() { throw new Error('trap failed'); },
  }))");
  napi_env raw_env = env;
  napi_value names;
  EXPECT_EQ(raw_env->napi_get_all_property_names(
                raw_env, proxy, napi_key_include_prototypes,
                napi_key_all_properties, napi_key_numbers_to_strings, &names),
            napi_pending_exception);
  EXPECT_EQ(env.GetAndClearPendingException()
                .As<Error>()
                .Get("message")
                .ToString()
                .Utf8Value(),
            "trap failed");
}

TEST_P(NAPITest, AllPropertyNamesKeepsPrototypeAliveAcrossTraps) {
  if (std::get<0>(GetParam()) != "QJS") {
    GTEST_SKIP() << "Only the QuickJS walk holds prototypes across traps";
  }
  HandleScope hscope(env);
  env.Global()["collectGarbage"] =
      Function::New(env, [](const CallbackInfo& info) -> Value {
        LEPUS_RunGC(LEPUS_GetRuntime(napi_get_env_context_quickjs(info.Env())));
        return info.Env().Undefined();
      });
  // The ownKeys trap drops the only reference to the proxy being walked, so
  // the collection reclaims it unless the walk itself owns or roots it.
  Value holder = eval(R"((function() {
    var holder = {a: 1};
    var ref;
    Object.setPrototypeOf(holder, new Proxy({}, {
      ownKeys: function() {
        Object.setPrototypeOf(holder, null);
        collectGarbage();
        if (ref.deref() === undefined) throw new Error('prototype collected');
        return [];
      },
    }));
    ref = new WeakRef(Object.getPrototypeOf(holder));
    return holder;
  })())");
  napi_env raw_env = env;
  napi_value names;
  EXPECT_EQ(raw_env->napi_get_all_property_names(
                raw_env, holder, napi_key_include_prototypes,
                napi_key_all_properties, napi_key_numbers_to_strings, &names),
            napi_ok);
}

TEST_P(NAPITest, AllPropertyNamesSkipsKeysWithoutDescriptor) {
  HandleScope hscope(env);
  // An extensible target lets ownKeys report a key it does not have.
  Value proxy = eval(R"(new Proxy({real: 1}, {
    ownKeys: function() { return ['ghost', 'real']; },
  }))");
  napi_env raw_env = env;
  napi_value names;
  // The filters napi_get_property_names passes through the adapter.
  ASSERT_EQ(raw_env->napi_get_all_property_names(
                raw_env, proxy, napi_key_include_prototypes,
                static_cast<napi_key_filter>(napi_key_enumerable |
                                             napi_key_skip_symbols),
                napi_key_numbers_to_strings, &names),
            napi_ok);
  Array array(env, names);
  ASSERT_EQ(array.Length(), 1);
  Value name = array[0u];
  EXPECT_EQ(name.As<String>().Utf8Value(), "real");
}

TEST_P(NAPITest, ArrayTest) {
  HandleScope hscope(env);
  eval("x = {1:2, '3':4, 5:'six', 'seven':['eight', 'nine']}");

  auto x = env.Global().Get("x").As<Object>();
  auto names = x.GetPropertyNames();
  auto length = names.Length();
  EXPECT_EQ(length, 4);

  std::unordered_set<std::string> str_names;
  for (size_t i = 0; i < length; i++) {
    Value n = names[i];
    EXPECT_TRUE(n.IsString());
    str_names.insert(n.As<String>().Utf8Value());
  }

  EXPECT_EQ(str_names.size(), 4);
  EXPECT_EQ(str_names.count("1"), 1);
  EXPECT_EQ(str_names.count("3"), 1);
  EXPECT_EQ(str_names.count("5"), 1);
  EXPECT_EQ(str_names.count("seven"), 1);

  Object seven = x.Get("seven").As<Object>();
  EXPECT_TRUE(seven.IsArray());
  Array arr = seven.As<Array>();

  EXPECT_EQ(arr.Length(), 2);
  EXPECT_EQ(arr.Get(uint32_t(0)).ToString().Utf8Value(), "eight");
  EXPECT_EQ(arr.Get(size_t(1)).ToString().Utf8Value(), "nine");
  EXPECT_EQ(arr.Get(size_t(2)).ToString().Utf8Value(), "undefined");

  EXPECT_EQ(seven.Get("0").ToString().Utf8Value(), "eight");
  EXPECT_EQ(seven.Get("1").ToString().Utf8Value(), "nine");
  seven["1"] = "modified";
  EXPECT_EQ(seven.Get("1").ToString().Utf8Value(), "modified");
  EXPECT_EQ(arr.Get(size_t(1)).ToString().Utf8Value(), "modified");
  seven.Set(String::New(env, "0"), "modified2");
  EXPECT_EQ(seven.Get("0").ToString().Utf8Value(), "modified2");
  EXPECT_EQ(arr.Get(uint32_t(0)).ToString().Utf8Value(), "modified2");

  Array alpha = Array::New(env, 4);
  EXPECT_TRUE(alpha.Get(uint32_t(0)).IsUndefined());
  EXPECT_TRUE(alpha.Get(size_t(3)).IsUndefined());
  EXPECT_EQ(alpha.Length(), 4);
  alpha.Set(uint32_t(0), "a");
  alpha.Set(size_t(1), "b");
  EXPECT_EQ(alpha.Length(), 4);
  alpha.Set(size_t(2), "c");
  alpha.Set(size_t(3), "d");
  EXPECT_EQ(alpha.Length(), 4);

  EXPECT_TRUE(
      function(
          "function (arr) { return "
          "arr.length == 4 && "
          "['a','b','c','d'].every(function(v,i) { return v === arr[i]}); }")
          .Call({alpha})
          .ToBoolean());
}

TEST_P(NAPITest, FunctionTest) {
  HandleScope hscope(env);

  Function f = function("() => 1");
  { f = function("() => 2"); }

  EXPECT_EQ(f.Call({}).ToNumber().Int32Value(), 2);

  // This tests all the function argument converters, and all the
  // non-lvalue overloads of call().
  f = function(
      "function(n, b, d, df, i, s1, s2, s3, s_sun, s_bad, o, a, f, v) { "
      "return "
      "n === null && "
      "b === true && "
      "d === 3.14 && "
      "Math.abs(df - 2.71) < 0.001 && "
      "i === 17 && "
      "s1 == 's1' && "
      "s2 == 's2' && "
      "s3 == 's3' && "
      "s_sun == 's\\u2600' && "
      "typeof s_bad == 'string' && "
      "typeof o == 'object' && "
      "Array.isArray(a) && "
      "typeof f == 'function' && "
      "v == 42 }");

  EXPECT_TRUE(
      f.Call({env.Null(), Napi::Boolean::New(env, true), Number::New(env, 3.14),
              Number::New(env, 2.71f), Number::New(env, 17),
              String::New(env, "s1"), String::New(env, "s2"),
              String::New(env, "s3"), String::New(env, u8"s\u2600"),
              // invalid UTF8 sequence due to unexpected continuation byte
              String::New(env, "s\x80"), Object::New(env), Array::New(env, 1),
              function("function(){}"), Number::New(env, 42)})
          .ToBoolean());

  Function flv = function(
      "function(s, o, a, f, v) { return "
      "s == 's' && "
      "typeof o == 'object' && "
      "Array.isArray(a) && "
      "typeof f == 'function' && "
      "v == 42 }");

  String s = String::New(env, "s");
  Object o = Object::New(env);
  Array a = Array::New(env, 1);
  Value v = Value::From(env, 42);
  EXPECT_TRUE(flv.Call({s, o, a, f, v}).ToBoolean());
}

TEST_P(NAPITest, FunctionThisTest) {
  Function checkPropertyFunction =
      function("function () { return this.a === 'a_property'; }");

  Object jsObject = Object::New(env);
  jsObject.Set("a", "a_property");

  class APropertyObject : public ScriptWrappable {
   public:
    APropertyObject(const CallbackInfo& info) {}

    static Class Create(Env env) {
      using Wrapped = ObjectWrap<APropertyObject>;

      return Wrapped::DefineClass(
          env, "Base",
          {
              Wrapped::InstanceAccessor("a", &APropertyObject::GetA),
          });
    }

   private:
    Value GetA(const CallbackInfo& info) {
      return String::New(info.Env(), "a_property");
    }
  };
  Object objectWrap = APropertyObject::Create(env).Get(env).New({});
  EXPECT_TRUE(checkPropertyFunction.Call(jsObject, {}).ToBoolean());
  EXPECT_TRUE(checkPropertyFunction.Call(objectWrap, {}).ToBoolean());
  EXPECT_FALSE(checkPropertyFunction.Call(Array::New(env, 5), {}).ToBoolean());
  EXPECT_FALSE(checkPropertyFunction.Call({}).ToBoolean());
}

TEST_P(NAPITest, FunctionConstructorTest) {
  Function ctor = function(
      "function (a) {"
      "  if (typeof a !== 'undefined') {"
      "   this.pika = a;"
      "  }"
      "}");
  ctor.Get("prototype").As<Object>()["pika"] = "chu";
  auto empty = ctor.New({});
  EXPECT_TRUE(empty.IsObject());
  EXPECT_EQ(empty.Get("pika").ToString().Utf8Value(), "chu");
  auto who = ctor.New({String::New(env, "who")});
  EXPECT_TRUE(who.IsObject());
  EXPECT_EQ(who.Get("pika").ToString().Utf8Value(), "who");

  auto instanceof = function("function (o ,b) { return o instanceof b; }");
  EXPECT_TRUE(instanceof.Call({empty, ctor}).ToBoolean());
  EXPECT_TRUE(instanceof.Call({who, ctor}).ToBoolean());

  auto dateCtor = env.Global().Get("Date").As<Function>();
  auto date = dateCtor.New({});
  EXPECT_TRUE(date.IsObject());
  EXPECT_TRUE(instanceof.Call({date, dateCtor}).ToBoolean());
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_GE(
      function("function (d) { return (new Date()).getTime() - d.getTime(); }")
          .Call({date})
          .ToNumber()
          .Uint32Value(),
      50);
}

TEST_P(NAPITest, InheritanceTest) {
  class Base : public ScriptWrappable {
   public:
    Base(const CallbackInfo& info) {
      this->obj.Reset(info[0].As<Object>(), 1);
    };

    static Class Create(Env env) {
      using Wrapped = ObjectWrap<Base>;

      return Wrapped::DefineClass(
          env, "Base",
          {Wrapped::InstanceMethod("add", &Base::Add),
           Wrapped::InstanceAccessor("num", &Base::GetNum, &Base::SetNum),
           Wrapped::InstanceAccessor("obj", &Base::GetObj),
           Wrapped::StaticValue("SBase", String::New(env, "SBase"))});
    }

    Value Add(const CallbackInfo& info) {
      add();
      return info.Env().Undefined();
    }

    Value GetNum(const CallbackInfo& info) {
      return Number::New(info.Env(), num);
    }

    void SetNum(const CallbackInfo& info, const Value& value) {
      num = value.As<Number>();
    }

    Value GetObj(const CallbackInfo& info) { return this->obj.Value(); }

    ObjectReference obj;

    void add() { num++; }
    int num = 0;
  };

  class Sub : public Base {
   public:
    static Class Create(Env env, const Class& BaseClass) {
      using Wrapped = ObjectWrap<Sub>;
      return Wrapped::DefineClass(
          env, "Sub",
          {Wrapped::InstanceMethod("sub", &Sub::SubTract),
           Wrapped::StaticValue("SSub", String::New(env, "SSub"))},
          nullptr, BaseClass);
    }
    Sub(const CallbackInfo& info) : Base(info){};

    void subtract() { num--; }

    Value SubTract(const CallbackInfo& info) {
      subtract();
      return info.Env().Undefined();
    }
  };

  HandleScope hscope(env);

  auto fun =
      env.RunScript(
             "(function bench(Base, Sub) {"
             "  const base = new Base({ a: 3 });"
             "  const sub = new Sub({ b : 2 });"
             "  base.add();"
             "  sub.add();"
             "  sub.sub();"
             "  return JSON.stringify([sub instanceof Sub, sub instanceof "
             "Base, base instanceof Sub, base instanceof Base, sub.num, "
             "base.num]);"
             "})")
          .As<Function>();
  auto BaseClass = Base::Create(env);
  auto SubClass = Sub::Create(env, BaseClass);
  auto BaseCons = BaseClass.Get(env);
  auto SubCons = SubClass.Get(env);
  env.Global().Set("Base", BaseCons);
  env.Global().Set("Sub", SubCons);
  EXPECT_EQ(fun.Call({BaseCons, SubCons}).As<String>().Utf8Value(),
            "[true,true,false,true,0,1]");
  EXPECT_EQ(BaseCons.Get("SBase").ToString().Utf8Value(), "SBase");
  EXPECT_EQ(SubCons.Get("SBase").ToString().Utf8Value(), "SBase");
  EXPECT_EQ(SubCons.Get("SSub").ToString().Utf8Value(), "SSub");

  EXPECT_TRUE(eval("Base.prototype.add").IsFunction());
  EXPECT_TRUE(eval("Object.prototype.hasOwnProperty.call(Sub.prototype, 'sub')")
                  .ToBoolean());

  EXPECT_TRUE(eval("Sub.prototype.sub").IsFunction());

  EXPECT_FALSE(eval("null instanceof Sub").ToBoolean());
}

TEST_P(NAPITest, DefinePropertiesShadowInherited) {
  HandleScope hscope(env);
  napi_env raw_env = env;
  napi_callback return_own = [](napi_env env,
                                napi_callback_info) -> napi_value {
    return String::New(env, "own");
  };
  napi_callback return_base = [](napi_env env,
                                 napi_callback_info) -> napi_value {
    return String::New(env, "base");
  };
  napi_callback constructor = [](napi_env env,
                                 napi_callback_info info) -> napi_value {
    napi_value self;
    env->napi_get_cb_info(env, info, nullptr, nullptr, &self, nullptr);
    return self;
  };

  Object object = eval(
                      "(function () {"
                      "  var proto = { set value(v) { throw 'set'; } };"
                      "  Object.defineProperty(proto, 'method', {"
                      "    value: function () { return 'base'; } });"
                      "  return Object.create(proto);"
                      "})()")
                      .As<Object>();
  napi_property_descriptor properties[] = {
      {"method", nullptr, return_own, nullptr, nullptr, nullptr,
       napi_default_method, nullptr},
      {"value", nullptr, nullptr, nullptr, nullptr, String::New(env, "own"),
       napi_default, nullptr},
  };
  ASSERT_EQ(raw_env->napi_define_properties(raw_env, object, 2, properties),
            napi_ok);
  EXPECT_EQ(function("function (o) {"
                     "  var d = Object.getOwnPropertyDescriptor(o, 'method');"
                     "  return [o.method(), d.writable, o.value].join();"
                     "}")
                .Call({object})
                .ToString()
                .Utf8Value(),
            "own,true,own");

  napi_property_descriptor base_method = {"method",     nullptr, return_base,
                                          nullptr,      nullptr, nullptr,
                                          napi_default, nullptr};
  napi_property_descriptor sub_method = {"method",     nullptr, return_own,
                                         nullptr,      nullptr, nullptr,
                                         napi_default, nullptr};
  napi_class base_class{}, sub_class{};
  ASSERT_EQ(raw_env->napi_define_class(raw_env, "Base", NAPI_AUTO_LENGTH,
                                       constructor, nullptr, 1, &base_method,
                                       nullptr, &base_class),
            napi_ok);
  ASSERT_EQ(raw_env->napi_define_class(raw_env, "Sub", NAPI_AUTO_LENGTH,
                                       constructor, nullptr, 1, &sub_method,
                                       base_class, &sub_class),
            napi_ok);
  napi_value sub{};
  ASSERT_EQ(raw_env->napi_class_get_function(raw_env, sub_class, &sub),
            napi_ok);
  EXPECT_EQ(function("function (Sub) { return new Sub().method(); }")
                .Call({Value(env, sub)})
                .ToString()
                .Utf8Value(),
            "own");
  raw_env->napi_release_class(raw_env, sub_class);
  raw_env->napi_release_class(raw_env, base_class);
}

TEST_P(NAPITest, InstanceData) {
  const static uint64_t KEY = 0xaabbcc;
  class InstanceData {
   public:
    int value = 233;
    ObjectReference object;
    static Value GetInstanceData(const CallbackInfo& info) {
      auto env = info.Env();
      return Number::New(env, env.GetInstanceData<InstanceData>(KEY)->value);
    }
  };

  env.AddCleanupHook<uint32_t>(
      [](uint32_t* num) {
        EXPECT_EQ(*num, 42);
        delete num;
      },
      new uint32_t(42));
  auto* d = new InstanceData();
  env.SetInstanceData(KEY, d);

  env.Global().Set("fun", Function::New(env, InstanceData::GetInstanceData));

  auto fun = env.RunScript(
                    "(function bench() {"
                    "  return fun();"
                    "})")
                 .As<Function>();
  d->object.Reset(fun, 1);
  EXPECT_EQ(fun.Call({}).As<Number>().Uint32Value(), 233);
  auto func = [](int*) { ADD_FAILURE() << "should not call"; };
  int a = 33;
  env.AddCleanupHook<int>(func, &a);
  env.RemoveCleanupHook<int>(func, &a);
}

TEST_P(NAPITest, CleanupHooksReleaseReferencesBeforeFinalizers) {
  auto runtime = GetParam().second();
  napi_env raw_env = runtime->Env();
  struct State {
    napi_env env;
    napi_ref reference = nullptr;
    std::vector<int> events;
  } state{raw_env};

  {
    HandleScope scope(raw_env);
    napi_value object = Object::New(raw_env);
    ASSERT_EQ(
        napi_create_reference_primjs(raw_env, object, 1, &state.reference),
        napi_ok);
    ASSERT_EQ(napi_set_instance_data_primjs(
                  raw_env, &state,
                  [](napi_env, void* data, void*) {
                    auto* state = static_cast<State*>(data);
                    EXPECT_EQ(state->reference, nullptr);
                    EXPECT_EQ(state->events, std::vector<int>({1}));
                    state->events.push_back(2);
                  },
                  nullptr),
              napi_ok);
    ASSERT_EQ(napi_add_env_cleanup_hook_primjs(
                  raw_env,
                  [](void* data) {
                    auto* state = static_cast<State*>(data);
                    ASSERT_NE(state->env->ctx, nullptr);
                    EXPECT_TRUE(state->events.empty());
                    uint32_t count = 1;
                    EXPECT_EQ(napi_reference_unref_primjs(
                                  state->env, state->reference, &count),
                              napi_ok);
                    EXPECT_EQ(count, 0u);
                    EXPECT_EQ(napi_delete_reference_primjs(state->env,
                                                           state->reference),
                              napi_ok);
                    state->reference = nullptr;
                    state->events.push_back(1);
                  },
                  &state),
              napi_ok);
  }

  runtime.reset();
  EXPECT_EQ(state.events, std::vector<int>({1, 2}));
}

TEST_P(NAPITest, DetachingRuntimeDoesNotRunEnvCleanupHooks) {
  auto runtime = GetParam().second();
  napi_env raw_env = runtime->Env();
  int calls[2] = {0, 0};
  Env(raw_env).AddCleanupHook<int>([](int* calls) { ++*calls; }, &calls[0]);
  ASSERT_EQ(
      napi_add_env_cleanup_hook_primjs(
          raw_env, [](void* data) { ++*static_cast<int*>(data); }, &calls[1]),
      napi_ok);
  napi_detach_runtime(raw_env);
  EXPECT_EQ(calls[0], 0);
  EXPECT_EQ(calls[1], 0);

  napi_runtime_configuration configuration =
      napi_create_runtime_configuration();
  napi_attach_runtime_with_configuration(raw_env, configuration);
  napi_delete_runtime_configuration(configuration);
  EXPECT_EQ(calls[0], 0);
  EXPECT_EQ(calls[1], 0);
  runtime.reset();
  EXPECT_EQ(calls[0], 1);
  EXPECT_EQ(calls[1], 1);
}

TEST(NAPIEnvCleanup, ReverseOrderAfterRemovalAndInsertion) {
  napi_env raw_env = napi_new_env();
  std::vector<int> calls;
  struct Hook {
    std::vector<int>* calls;
    int value;
  } hooks[] = {{&calls, 1}, {&calls, 2}, {&calls, 3}, {&calls, 4}};
  auto callback = +[](void* data) {
    auto* hook = static_cast<Hook*>(data);
    hook->calls->push_back(hook->value);
  };
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &hooks[0]),
            napi_ok);
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &hooks[1]),
            napi_ok);
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &hooks[2]),
            napi_ok);
  ASSERT_EQ(napi_remove_env_cleanup_hook_primjs(raw_env, callback, &hooks[1]),
            napi_ok);
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &hooks[3]),
            napi_ok);
  napi_free_env(raw_env);
  EXPECT_EQ(calls, std::vector<int>({4, 3, 1}));
}

TEST(NAPIEnvCleanup, HookCanRemoveAnotherHookAndAddANewHook) {
  napi_env raw_env = napi_new_env();
  std::vector<int> calls;
  struct State {
    napi_env env;
    std::vector<int>* calls;
  } state{raw_env, &calls};
  auto removed =
      +[](void* data) { static_cast<State*>(data)->calls->push_back(1); };
  struct Mutation {
    State* state;
    void (*removed)(void*);
  } mutation{&state, removed};
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, removed, &state),
            napi_ok);
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(
                raw_env,
                [](void* data) {
                  auto* mutation = static_cast<Mutation*>(data);
                  auto* state = mutation->state;
                  state->calls->push_back(2);
                  EXPECT_EQ(napi_remove_env_cleanup_hook_primjs(
                                state->env, mutation->removed, state),
                            napi_ok);
                  EXPECT_EQ(
                      napi_add_env_cleanup_hook_primjs(
                          state->env,
                          [](void* data) {
                            static_cast<State*>(data)->calls->push_back(3);
                          },
                          state),
                      napi_ok);
                },
                &mutation),
            napi_ok);
  napi_free_env(raw_env);
  EXPECT_EQ(calls, std::vector<int>({2, 3}));
}

TEST(NAPIEnvCleanup, RecursiveFreeDoesNotDestroyEnvDuringHook) {
  for (bool adapter : {false, true}) {
    napi_env raw_env = napi_new_env();
    struct State {
      napi_env env;
      int calls = 0;
    } state{raw_env};
    auto callback = +[](void* data) {
      auto* state = static_cast<State*>(data);
      napi_free_env(state->env);
      ASSERT_NE(state->env->state, nullptr);
      ++state->calls;
    };
    if (adapter) {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &state),
                napi_ok);
    } else {
      Env(raw_env).AddCleanupHook(callback, &state);
    }
    napi_free_env(raw_env);
    EXPECT_EQ(state.calls, 1);
  }
}

TEST_P(NAPITest, LegacyCleanupHooksKeepLateLifecycle) {
  auto runtime = GetParam().second();
  napi_env raw_env = runtime->Env();
  struct State {
    napi_env env;
    std::vector<int> events;
  } state{raw_env};
  ASSERT_EQ(napi_set_instance_data_primjs(
                raw_env, &state,
                [](napi_env, void* data, void*) {
                  auto* state = static_cast<State*>(data);
                  EXPECT_TRUE(state->events.empty());
                  state->events.push_back(1);
                },
                nullptr),
            napi_ok);
  Env(raw_env).AddCleanupHook(
      [](void* data) {
        auto* state = static_cast<State*>(data);
        EXPECT_EQ(state->env->ctx, nullptr);
        EXPECT_EQ(state->events, std::vector<int>({1}));
        state->events.push_back(2);
      },
      &state);
  runtime.reset();
  EXPECT_EQ(state.events, std::vector<int>({1, 2}));
}

TEST_P(NAPITest, MixedCleanupHooksKeepEachLifecycle) {
  for (bool adapter_first : {false, true}) {
    auto runtime = GetParam().second();
    napi_env raw_env = runtime->Env();
    struct State {
      napi_env env;
      std::vector<int> events;
    } state{raw_env};
    ASSERT_EQ(napi_set_instance_data_primjs(
                  raw_env, &state,
                  [](napi_env, void* data, void*) {
                    auto* state = static_cast<State*>(data);
                    EXPECT_EQ(state->events, std::vector<int>({1}));
                    state->events.push_back(2);
                  },
                  nullptr),
              napi_ok);
    auto adapter = +[](void* data) {
      auto* state = static_cast<State*>(data);
      EXPECT_NE(state->env->ctx, nullptr);
      EXPECT_TRUE(state->events.empty());
      state->events.push_back(1);
    };
    auto legacy = +[](void* data) {
      auto* state = static_cast<State*>(data);
      EXPECT_EQ(state->env->ctx, nullptr);
      EXPECT_EQ(state->events, std::vector<int>({1, 2}));
      state->events.push_back(3);
    };
    if (adapter_first) {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, adapter, &state),
                napi_ok);
    }
    Env(raw_env).AddCleanupHook(legacy, &state);
    if (!adapter_first) {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, adapter, &state),
                napi_ok);
    }
    runtime.reset();
    EXPECT_EQ(state.events, std::vector<int>({1, 2, 3}));
  }
}

TEST_P(NAPITest, DuplicateCleanupRegistrationKeepsOriginalSource) {
  for (bool adapter_first : {false, true}) {
    auto runtime = GetParam().second();
    napi_env raw_env = runtime->Env();
    struct State {
      napi_env env;
      bool adapter_first;
      bool finalized = false;
      int calls = 0;
    } state{raw_env, adapter_first};
    ASSERT_EQ(napi_set_instance_data_primjs(
                  raw_env, &state,
                  [](napi_env, void* data, void*) {
                    auto* state = static_cast<State*>(data);
                    EXPECT_EQ(state->calls, state->adapter_first ? 1 : 0);
                    state->finalized = true;
                  },
                  nullptr),
              napi_ok);
    auto callback = +[](void* data) {
      auto* state = static_cast<State*>(data);
      EXPECT_EQ(state->env->ctx != nullptr, state->adapter_first);
      EXPECT_EQ(state->finalized, !state->adapter_first);
      ++state->calls;
    };
    if (adapter_first) {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &state),
                napi_ok);
    }
    Env(raw_env).AddCleanupHook(callback, &state);
    if (!adapter_first) {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &state),
                napi_ok);
    }
    runtime.reset();
    EXPECT_EQ(state.calls, 1);
  }
}

TEST_P(NAPITest, CleanupHooksCanBeRemovedThroughEitherAPI) {
  for (bool registered_as_adapter : {false, true}) {
    auto runtime = GetParam().second();
    napi_env raw_env = runtime->Env();
    int calls = 0;
    auto callback = +[](void* data) { ++*static_cast<int*>(data); };
    if (registered_as_adapter) {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &calls),
                napi_ok);
      Env(raw_env).RemoveCleanupHook(callback, &calls);
    } else {
      Env(raw_env).AddCleanupHook(callback, &calls);
      ASSERT_EQ(napi_remove_env_cleanup_hook_primjs(raw_env, callback, &calls),
                napi_ok);
    }
    runtime.reset();
    EXPECT_EQ(calls, 0);
  }
}

TEST_P(NAPITest, HookMovedToLegacyDuringCleanupStaysLate) {
  auto runtime = GetParam().second();
  napi_env raw_env = runtime->Env();
  struct State {
    napi_env env;
    void (*target)(void*) = nullptr;
    std::vector<int> events;
  } state{raw_env};
  state.target = +[](void* data) {
    auto* state = static_cast<State*>(data);
    EXPECT_EQ(state->env->ctx, nullptr);
    EXPECT_EQ(state->events, std::vector<int>({1, 2}));
    state->events.push_back(3);
  };
  ASSERT_EQ(napi_set_instance_data_primjs(
                raw_env, &state,
                [](napi_env, void* data, void*) {
                  auto* state = static_cast<State*>(data);
                  EXPECT_EQ(state->events, std::vector<int>({1}));
                  state->events.push_back(2);
                },
                nullptr),
            napi_ok);
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, state.target, &state),
            napi_ok);
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(
                raw_env,
                [](void* data) {
                  auto* state = static_cast<State*>(data);
                  EXPECT_NE(state->env->ctx, nullptr);
                  EXPECT_EQ(napi_remove_env_cleanup_hook_primjs(
                                state->env, state->target, state),
                            napi_ok);
                  Env(state->env).AddCleanupHook(state->target, state);
                  state->events.push_back(1);
                },
                &state),
            napi_ok);
  runtime.reset();
  EXPECT_EQ(state.events, std::vector<int>({1, 2, 3}));
}

TEST_P(NAPITest, AdapterCleanupCannotRecursivelyFreeOrDrainEnv) {
  auto runtime = GetParam().second();
  napi_env raw_env = runtime->Env();
  struct State {
    napi_env env;
    int calls = 0;
  } state{raw_env};
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(
                raw_env,
                [](void* data) {
                  auto* state = static_cast<State*>(data);
                  auto* context = state->env->ctx;
                  EXPECT_NE(context, nullptr);
                  napi_free_env(state->env);
                  EXPECT_EQ(state->env->ctx, context);
                  EXPECT_FALSE(napi_run_adapter_cleanup_hooks(state->env));
                  EXPECT_EQ(state->env->ctx, context);
                  ++state->calls;
                },
                &state),
            napi_ok);
  runtime.reset();
  EXPECT_EQ(state.calls, 1);
}

TEST(NAPIEnvCleanup, LegacyHooksKeepExistingReverseOrder) {
  napi_env raw_env = napi_new_env();
  std::vector<int> calls;
  struct Hook {
    std::vector<int>* calls;
    int value;
  } hooks[] = {{&calls, 1}, {&calls, 2}, {&calls, 3}};
  auto callback = +[](Hook* hook) { hook->calls->push_back(hook->value); };
  for (auto& hook : hooks) Env(raw_env).AddCleanupHook(callback, &hook);
  napi_free_env(raw_env);
  EXPECT_EQ(calls, std::vector<int>({3, 2, 1}));
}

TEST(NAPIEnvCleanup, LegacyRemovalKeepsExistingQueueSizeOrder) {
  napi_env raw_env = napi_new_env();
  std::vector<int> calls;
  struct Hook {
    std::vector<int>* calls;
    int value;
  } hooks[] = {{&calls, 1}, {&calls, 2}, {&calls, 3}, {&calls, 4}};
  auto callback = +[](Hook* hook) { hook->calls->push_back(hook->value); };
  for (int i = 0; i < 3; ++i) Env(raw_env).AddCleanupHook(callback, &hooks[i]);
  Env(raw_env).RemoveCleanupHook(callback, &hooks[0]);
  Env(raw_env).RemoveCleanupHook(callback, &hooks[1]);
  Env(raw_env).AddCleanupHook(callback, &hooks[3]);
  napi_free_env(raw_env);
  // Preserve the legacy size-based order rather than adapter registration
  // order.
  EXPECT_EQ(calls, std::vector<int>({3, 4}));
}

TEST(NAPIEnvCleanup, SeparateQueuesRunAdapterBeforeLegacyWithoutContext) {
  napi_env raw_env = napi_new_env();
  std::vector<int> calls;
  struct Hook {
    std::vector<int>* calls;
    int value;
  } hooks[] = {{&calls, 1}, {&calls, 2}, {&calls, 3}, {&calls, 4}};
  auto callback = +[](void* data) {
    auto* hook = static_cast<Hook*>(data);
    hook->calls->push_back(hook->value);
  };
  for (int i = 0; i < 4; ++i) {
    if (i % 2 == 0) {
      ASSERT_EQ(
          raw_env->napi_add_env_cleanup_hook(raw_env, callback, &hooks[i]),
          napi_ok);
    } else {
      ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &hooks[i]),
                napi_ok);
    }
  }
  napi_free_env(raw_env);
  // Each queue has its own order; equal numbers across queues are never sorted
  // together. The native fallback runs the adapter phase before the legacy one.
  EXPECT_EQ(calls, std::vector<int>({4, 2, 3, 1}));
}

TEST(NAPIEnvCleanup, AdapterRegistrationsDoNotChangeLegacyNumbering) {
  napi_env raw_env = napi_new_env();
  std::vector<int> calls;
  struct Hook {
    std::vector<int>* calls;
    int value;
  } hooks[] = {{&calls, 1}, {&calls, 2}, {&calls, 3}, {&calls, 4}};
  auto callback = +[](void* data) {
    auto* hook = static_cast<Hook*>(data);
    hook->calls->push_back(hook->value);
  };
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(raw_env->napi_add_env_cleanup_hook(raw_env, callback, &hooks[i]),
              napi_ok);
  }
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(
        raw_env->napi_remove_env_cleanup_hook(raw_env, callback, &hooks[i]),
        napi_ok);
  }
  int adapter_calls[2] = {0, 0};
  for (int& count : adapter_calls) {
    ASSERT_EQ(
        napi_add_env_cleanup_hook_primjs(
            raw_env, [](void* data) { ++*static_cast<int*>(data); }, &count),
        napi_ok);
  }
  ASSERT_EQ(raw_env->napi_add_env_cleanup_hook(raw_env, callback, &hooks[3]),
            napi_ok);
  napi_free_env(raw_env);
  EXPECT_EQ(calls, std::vector<int>({3, 4}));
  EXPECT_EQ(adapter_calls[0], 1);
  EXPECT_EQ(adapter_calls[1], 1);
}

TEST(NAPIEnvCleanup, NativeFallbackDrainsHooksAddedAcrossBothQueues) {
  napi_env raw_env = napi_new_env();
  struct State {
    napi_env env;
    std::vector<int> calls;
  } state{raw_env};
  ASSERT_EQ(
      napi_add_env_cleanup_hook_primjs(
          raw_env,
          [](void* data) {
            auto* state = static_cast<State*>(data);
            state->calls.push_back(1);
            EXPECT_EQ(
                state->env->napi_add_env_cleanup_hook(
                    state->env,
                    [](void* data) {
                      auto* state = static_cast<State*>(data);
                      state->calls.push_back(2);
                      EXPECT_EQ(
                          napi_add_env_cleanup_hook_primjs(
                              state->env,
                              [](void* data) {
                                auto* state = static_cast<State*>(data);
                                state->calls.push_back(4);
                                napi_free_env(state->env);
                                EXPECT_EQ(state->env->ctx, nullptr);
                                EXPECT_FALSE(
                                    napi_run_adapter_cleanup_hooks(state->env));
                              },
                              state),
                          napi_ok);
                    },
                    state),
                napi_ok);
          },
          &state),
      napi_ok);
  ASSERT_EQ(raw_env->napi_add_env_cleanup_hook(
                raw_env,
                [](void* data) {
                  auto* state = static_cast<State*>(data);
                  state->calls.push_back(3);
                },
                &state),
            napi_ok);
  napi_free_env(raw_env);
  EXPECT_EQ(state.calls, std::vector<int>({1, 2, 3, 4}));
}

TEST(NAPIEnvCleanup, RunningHookMovedAcrossQueuesIsConsumedOnce) {
  for (bool adapter_first : {false, true}) {
    napi_env raw_env = napi_new_env();
    struct State {
      napi_env env;
      bool adapter_first;
      void (*callback)(void*) = nullptr;
      int calls = 0;
    } state{raw_env, adapter_first};
    state.callback = +[](void* data) {
      auto* state = static_cast<State*>(data);
      if (++state->calls != 1) return;
      ASSERT_EQ(state->env->napi_remove_env_cleanup_hook(
                    state->env, state->callback, state),
                napi_ok);
      if (state->adapter_first) {
        ASSERT_EQ(state->env->napi_add_env_cleanup_hook(state->env,
                                                        state->callback, state),
                  napi_ok);
      } else {
        ASSERT_EQ(napi_add_env_cleanup_hook_primjs(state->env, state->callback,
                                                   state),
                  napi_ok);
      }
    };
    if (adapter_first) {
      ASSERT_EQ(
          napi_add_env_cleanup_hook_primjs(raw_env, state.callback, &state),
          napi_ok);
    } else {
      ASSERT_EQ(
          raw_env->napi_add_env_cleanup_hook(raw_env, state.callback, &state),
          napi_ok);
    }
    napi_free_env(raw_env);
    EXPECT_EQ(state.calls, 1);
  }
}

TEST(NAPIEnvCleanup, LegacyOnlyDetachDoesNotCallScopeAPIs) {
  napi_env raw_env = napi_new_env();
  int calls = 0;
  Env(raw_env).AddCleanupHook(
      +[](int* count) { ++*count; }, &calls);
  raw_env->napi_open_handle_scope = [](napi_env, napi_handle_scope*) {
    ADD_FAILURE() << "Legacy-only detach must not open a handle scope";
    return napi_generic_failure;
  };
  raw_env->napi_close_handle_scope = [](napi_env, napi_handle_scope) {
    ADD_FAILURE() << "Legacy-only detach must not close a handle scope";
    return napi_generic_failure;
  };
  // A non-null sentinel exercises the attached-context branch without an
  // engine.
  raw_env->ctx = reinterpret_cast<napi_context>(&calls);
  EXPECT_TRUE(napi_run_adapter_cleanup_hooks(raw_env));
  EXPECT_EQ(calls, 0);
  raw_env->ctx = nullptr;
  napi_free_env(raw_env);
  EXPECT_EQ(calls, 1);
}

TEST(NAPIEnvCleanup, HooksWithoutAContextWaitForFreeEnv) {
  napi_env raw_env = napi_new_env();
  int calls[2] = {0, 0};
  auto callback = +[](void* data) { ++*static_cast<int*>(data); };
  ASSERT_EQ(napi_add_env_cleanup_hook_primjs(raw_env, callback, &calls[0]),
            napi_ok);
  Env(raw_env).AddCleanupHook(callback, &calls[1]);
  EXPECT_TRUE(napi_run_adapter_cleanup_hooks(raw_env));
  EXPECT_EQ(calls[0], 0);
  EXPECT_EQ(calls[1], 0);
  napi_free_env(raw_env);
  EXPECT_EQ(calls[0], 1);
  EXPECT_EQ(calls[1], 1);
}

TEST(NAPIEnvCleanup, LegacyFallbackCanRegisterNativeAdapterHook) {
  napi_env raw_env = napi_new_env();
  struct State {
    napi_env env;
    std::vector<int> events;
  } state{raw_env};
  Env(raw_env).AddCleanupHook(
      [](void* data) {
        auto* state = static_cast<State*>(data);
        state->events.push_back(1);
        EXPECT_EQ(napi_add_env_cleanup_hook_primjs(
                      state->env,
                      [](void* data) {
                        auto* state = static_cast<State*>(data);
                        EXPECT_EQ(state->env->ctx, nullptr);
                        state->events.push_back(2);
                      },
                      state),
                  napi_ok);
      },
      &state);
  napi_free_env(raw_env);
  EXPECT_EQ(state.events, std::vector<int>({1, 2}));
}

TEST_P(NAPITest, TypeChecking) {
  class Base : public ScriptWrappable {
   public:
    Base(const CallbackInfo& info){};

    static Class Create(Env env) {
      using Wrapped = ObjectWrap<Base>;

      return Wrapped::DefineClass(
          env, "Base",
          {Wrapped::InstanceAccessor("num", &Base::GetNum, &Base::SetNum)});
    }

    Value GetNum(const CallbackInfo& info) {
      return Number::New(info.Env(), num);
    }

    void SetNum(const CallbackInfo& info, const Value& value) {
      num = value.As<Number>();
    }

    int num = 0;
  };

  class Sub : public Base {
   public:
    static Class Create(Env env, const Class& BaseClass) {
      using Wrapped = ObjectWrap<Sub>;
      return Wrapped::DefineClass(
          env, "Sub", {Wrapped::InstanceAccessor("sub", &Sub::GetSub)}, nullptr,
          BaseClass);
    }
    Sub(const CallbackInfo& info) : Base(info){};

    bool isSub = true;
    Value GetSub(const CallbackInfo& info) {
      return Napi::Boolean::New(info.Env(), isSub);
    }
  };

  class Other : public ScriptWrappable {
   public:
    Other(const CallbackInfo& info){};

    static Class Create(Env env) {
      using Wrapped = ObjectWrap<Other>;

      return Wrapped::DefineClass(
          env, "Other",
          {Wrapped::InstanceAccessor("str", &Other::GetStr, &Other::SetStr)});
    }

    Value GetStr(const CallbackInfo& info) {
      return String::New(info.Env(), str);
    }

    void SetStr(const CallbackInfo& info, const Value& value) {
      str = value.As<String>();
    }

    std::string str;
  };

  class JSModule {
   public:
    class ValueWrap {
     public:
      ValueWrap(JSModule* module, int val, std::string name)
          : val_(val), name_(name), module_(module) {}
      int value() { return val_; }
      std::string& name() { return name_; }
      JSModule* GetJSModule() { return module_; }

     private:
      int val_;
      std::string name_;
      JSModule* module_;
    };

    JSModule() {
      methodMap_["prop1"] = std::make_shared<ValueWrap>(this, 1, "prop1");
      methodMap_["prop2"] = std::make_shared<ValueWrap>(this, 2, "prop2");
      methodMap_["prop3"] = std::make_shared<ValueWrap>(this, 3, "prop3");
      methodMap_["prop4"] = std::make_shared<ValueWrap>(this, 4, "prop4");
    }

    const std::unordered_map<std::string, std::shared_ptr<ValueWrap>>&
    GetMap() {
      return methodMap_;
    }

    Napi::Value GetConstructor() { return constructor_; }

    void SetConstructor(Value constructor) { constructor_ = constructor; }

    Value invokeMethod(Env env, ValueWrap* val) {
      return Napi::Number::From(env, val->value());
    }

   private:
    Value constructor_;
    std::unordered_map<std::string, std::shared_ptr<ValueWrap>> methodMap_;
  };

  class JSModuleWrap : public ScriptWrappable {
   public:
    JSModuleWrap(const CallbackInfo& info) {
      Napi::External value = info[0].As<Napi::External>();
      js_module_ = reinterpret_cast<JSModule*>(value.Data());
    };

    static Value CreateFromJSModule(Env env,
                                    std::shared_ptr<JSModule>& module) {
      Value constructor = module->GetConstructor();
      Napi::External v =
          Napi::External::New(env, module.get(), nullptr, nullptr);

      Napi::Value arg = Napi::Value::From(env, v);
      if (constructor.IsFunction()) {
        return constructor.As<Function>().New({arg});
      }
      using Wrapped = ObjectWrap<JSModuleWrap>;
      std::vector<Wrapped::PropertyDescriptor> properties;
      auto moduleMap = module->GetMap();
      for (auto it : moduleMap) {
        properties.push_back(Wrapped::InstanceAccessor(
            Napi::String::New(env, it.first.c_str()), &JSModuleWrap::GetValue,
            nullptr, napi_default, it.second.get()));
      }
      auto construtor =
          Wrapped::DefineClass(env, "JSModuleWrap", properties).Get(env);
      module->SetConstructor(Value::From(env, construtor));
      return construtor.New({arg});
    }

    Value GetValue(const CallbackInfo& info) {
      Value thisValue = info.This();
      Env env = info.Env();
      auto obj = thisValue.As<Object>();
      JSModuleWrap* moduleWrap = ObjectWrap<JSModuleWrap>::Unwrap(obj);
      if (!moduleWrap) {
        Error::New(info.Env(), "js module wrap is not an object")
            .ThrowAsJavaScriptException();
        return Value();
      }

      Function func = Function::New(
          env,
          [](const CallbackInfo& info) -> Value {
            JSModule::ValueWrap* value =
                reinterpret_cast<JSModule::ValueWrap*>(info.Data());
            return value->GetJSModule()->invokeMethod(info.Env(), value);
          },
          "GetValueCallback", info.Data());
      return Napi::Value::From(info.Env(), func);
    }

   private:
    JSModule* js_module_;
  };

  HandleScope hscope(env);

  env.Global()["test"] =
      Function::New(env, [](const CallbackInfo& info) -> Value {
        auto env = info.Env();
        auto value = info[0];
        if (!value.IsObject()) {
          Error::New(env, "not an object").ThrowAsJavaScriptException();
          return Value();
        }
        auto obj = value.As<Object>();
        {
          Other* ptr = ObjectWrap<Other>::Unwrap(obj);
          if (ptr) {
            return String::New(env, "Other");
          }
        }
        {
          Sub* ptr = ObjectWrap<Sub>::Unwrap(obj);
          if (ptr) {
            return String::New(env, "Sub");
          }
        }
        {
          Base* ptr = ObjectWrap<Base>::Unwrap(obj);
          if (ptr) {
            return String::New(env, "Base");
          }
        }
        return String::New(env, "???");
      });
  auto BaseClass = Base::Create(env);
  auto SubClass = Sub::Create(env, BaseClass);
  auto OtherClass = Other::Create(env);
  env.Global()["Base"] = BaseClass.Get(env);
  env.Global()["Sub"] = SubClass.Get(env);
  env.Global()["Other"] = OtherClass.Get(env);

#ifdef NAPI_CPP_RTTI
  auto str = env.RunScript(
                    "(function() {"
                    "  return test(new Base()) + test(new Sub()) + "
                    "test(new Other()) + test({});"
                    "})()")
                 .As<String>()
                 .Utf8Value();
  EXPECT_EQ(str, "BaseSubOther???");
#endif

  std::shared_ptr<JSModule> module = std::make_shared<JSModule>();
  env.Global()["JSMoudle"] = JSModuleWrap::CreateFromJSModule(env, module);

  auto val = env.RunScript(
                    "(function() {"
                    " return JSMoudle.prop2() + JSMoudle.prop1() + "
                    "JSMoudle.prop3() + JSMoudle.prop4();"
                    "})()")
                 .As<Number>();
  EXPECT_EQ(val.Int32Value(), 10);
}

TEST_P(NAPITest, Exception) {
  auto functionThatCatch =
      Function::New(env, [](const CallbackInfo& info) -> Value {
        auto env = info.Env();
        auto val = info[0];
        val.As<Function>().Call(0, nullptr);
        if (env.IsExceptionPending()) {
          return String::New(env, std::string("caught ") +
                                      env.GetAndClearPendingException()
                                          .As<Napi::Error>()
                                          .Get("message")
                                          .ToString()
                                          .Utf8Value() +
                                      " in native");
        }

        return String::New(env, "no throw");
      });
  auto functionThatThrow =
      Function::New(env, [](const CallbackInfo& info) -> Value {
        Error::New(info.Env(), "exception from native")
            .ThrowAsJavaScriptException();
        return Value();
      });

  auto jsFuncThatThrow =
      env.RunScript("(function () { throw new Error('exception from js'); })")
          .As<Function>();

  auto jsFuncThatCatch =
      env.RunScript(
             "(function (fn) { try { fn(); } catch (err) { "
             "return 'caught ' + err.message + ' in js'; } })")
          .As<Function>();

  EXPECT_EQ(functionThatCatch.Call({functionThatThrow}).ToString().Utf8Value(),
            "caught exception from native in native");
  EXPECT_EQ(jsFuncThatCatch.Call({jsFuncThatThrow}).ToString().Utf8Value(),
            "caught exception from js in js");
  EXPECT_EQ(functionThatCatch.Call({jsFuncThatThrow}).ToString().Utf8Value(),
            "caught exception from js in native");
  EXPECT_EQ(jsFuncThatCatch.Call({functionThatThrow}).ToString().Utf8Value(),
            "caught exception from native in js");
}

namespace {
Napi::Value Add(const Napi::CallbackInfo& info) {
  Napi::Env env = info.Env();
  auto v = info[0];
  if (!v.IsNumber()) {
    return Napi::Value::From(env, 24);
  }

  return Napi::Value::From(env, v.As<Napi::Number>().Int32Value() + 1);
}

Napi::Object ModAInit(Napi::Env env, Napi::Object exports) {
  exports["num"] = 33;
  exports["add"] = Napi::Function::New(env, &Add, "add");
  return exports;
}
}  // namespace

NODE_API_MODULE(mod_a, ModAInit)

TEST_P(NAPITest, Module) {
  HandleScope hscope(env);

  napi_setup_loader(env, "loaderA");

  auto num = env.RunScript(
                    "const mod_a = loaderA.load('mod_a');\n"
                    "mod_a.add(mod_a.num)")
                 .As<Number>()
                 .Int32Value();
  EXPECT_EQ(num, 34);
}

TEST_P(NAPITest, UncaughtException) {
  std::string err_message;

  napi_runtime_configuration conf = napi_create_runtime_configuration();
  napi_runtime_config_uncaught_handler(
      conf,
      [](napi_env env, napi_value exception, void* data) {
        *reinterpret_cast<std::string*>(data) =
            Napi::Value(env, exception).ToString().Utf8Value();
      },
      &err_message);
  napi_detach_runtime(static_cast<napi_env>(env));
  napi_attach_runtime_with_configuration(env, conf);
  napi_delete_runtime_configuration(conf);

  {
    HandleScope hscope(env);
    ErrorScope escope(env);
    env.RunScript("throw new Error('are you ok?');");
  }

  EXPECT_EQ(err_message, "Error: are you ok?");
}

TEST_P(NAPITest, External) {
  int* num = new int(233);

  Napi::External v = Napi::External::New(
      env, num,
      [](napi_env, void* data, void*) {
        int* num = reinterpret_cast<int*>(data);
        EXPECT_EQ(*num, 233);
        delete num;
      },
      nullptr);

  EXPECT_EQ(v.Data(), num);
}

TEST_P(NAPITest, Equals) {
  if (std::get<0>(GetParam()) != "QJS") {
    // FIXME quickjs have no such functions
    EXPECT_TRUE(
        Napi::Number::New(env, 233).StrictEquals(Napi::Number::New(env, 233)));
    auto obj = Napi::Object::New(env);
    EXPECT_TRUE(obj.StrictEquals(obj));
    EXPECT_TRUE(
        Napi::Number::New(env, 233).Equals(Napi::String::New(env, "233")));
  }
}

TEST_P(NAPITest, InvalidUTF8String) {
#ifdef ENABLE_MONITOR
  if (std::get<0>(GetParam()) != "QJS") {
    std::map<std::vector<uint8_t>, std::string> testcases = {
        {{0xfc, 0xB0, 0x80, 0x80, 0x80, 0x80, 0x61}, "������a"},
        {{32, 128, 33, 34}, " �!\""},
        {{0xe6, 0x88, 0x61}, "�a"},
        {{0xf4, 0x90, 0x80, 0x80}, "����"},
        {{0xf0, 0x9f, 0x98, 0x81}, "😁"},
        {{0xC0, 0xBF}, "��"}};

    for (auto& i : testcases) {
      std::string str(i.first.begin(), i.first.end());
      auto napi_string = Napi::String::New(env, str.c_str(), str.length());
      EXPECT_EQ(napi_string.Utf8Value(), i.second);
    }
  }
#endif
}

TEST_P(NAPITest, RunScriptWithLength) {
  std::string src = "123456";
  auto ret = env.RunScript(src.c_str(), 3, "");
  EXPECT_EQ(ret.ToString().Utf8Value(), "123");
}

TEST_P(NAPITest, ThrowingFinalizationCleanupDoesNotFailCall) {
  HandleScope hscope(env);
  // Under reference counting the call's job draining runs the cleanup.
  Napi::Function register_target =
      env.RunScript(
             "var registry = new FinalizationRegistry(function() {"
             "  throw new Error('cleanup');"
             "});"
             "(function() { registry.register({}, 0); })")
          .As<Napi::Function>();
  napi_value result;
  EXPECT_EQ(napi_ok,
            NAPI_ENV_CALL(call_function, static_cast<napi_env>(env),
                          env.Global(), register_target, 0, nullptr, &result));
  EXPECT_FALSE(env.IsExceptionPending());
}

TEST_P(NAPITest, GetValueUint32LegacyCoercionAndAdapterCheck) {
  HandleScope hscope(env);
  napi_env raw_env = static_cast<napi_env>(env);

  struct CoercionCase {
    const char* expr;
    uint32_t expected;
    bool is_number;
  };
  const CoercionCase cases[] = {
      {"0", 0U, true},
      {"42", 42U, true},
      {"-1", 0xffffffffU, true},
      {"'0'", 0U, false},
      {"'42'", 42U, false},
      {"'4294967295'", 0xffffffffU, false},
      {"''", 0U, false},
      {"true", 1U, false},
      {"false", 0U, false},
      {"null", 0U, false},
      {"new Number(7)", 7U, false},
      {"({ valueOf: function() { return 9; } })", 9U, false},
  };

  for (const auto& tc : cases) {
    Value val = env.RunScript(tc.expr);
    uint32_t legacy_out = 0xdeadbeefU;
    EXPECT_EQ(raw_env->napi_get_value_uint32(raw_env, val, &legacy_out),
              napi_ok)
        << tc.expr;
    EXPECT_EQ(legacy_out, tc.expected) << tc.expr;
    EXPECT_EQ(val.As<Number>().Uint32Value(), tc.expected) << tc.expr;
    EXPECT_FALSE(env.IsExceptionPending()) << tc.expr;

    uint32_t adapter_out = 0xdeadbeefU;
    napi_status adapter_status =
        napi_get_value_uint32_primjs(raw_env, val, &adapter_out);
    if (tc.is_number) {
      EXPECT_EQ(adapter_status, napi_ok) << tc.expr;
      EXPECT_EQ(adapter_out, tc.expected) << tc.expr;
    } else {
      EXPECT_EQ(adapter_status, napi_number_expected) << tc.expr;
      EXPECT_EQ(adapter_out, 0xdeadbeefU) << tc.expr;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    EngineTest, NAPITest, ::testing::ValuesIn(test::runtimeFactory),
    [](const testing::TestParamInfo<NAPITest::ParamType>& info) {
      return std::get<0>(info.param);
    });

TEST_P(NAPITest, NapiCreateExteranArrayBuffer) {
  {
    HandleScope hscope(env);
    size_t length = 8;
    uint8_t* data = new uint8_t[length];
    for (size_t i = 0; i < length; i++) {
      data[i] = static_cast<uint8_t>(i);
    }

    Napi::ArrayBuffer arrayBuffer = Napi::ArrayBuffer::New(
        env, data, length,
        [](napi_env, void* data, void*) {
          delete[] static_cast<uint8_t*>(data);
        },
        nullptr);

    EXPECT_EQ(arrayBuffer.ByteLength(), length);
    uint8_t* arrayData = static_cast<uint8_t*>(arrayBuffer.Data());
    for (size_t i = 0; i < length; i++) {
      EXPECT_EQ(arrayData[i], static_cast<uint8_t>(i));
    }

    // Modify the data and check if the changes are reflected
    for (size_t i = 0; i < length; i++) {
      arrayData[i] = static_cast<uint8_t>(length - i);
    }

    for (size_t i = 0; i < length; i++) {
      EXPECT_EQ(arrayData[i], static_cast<uint8_t>(length - i));
    }
  }

  {
    HandleScope scope{env};
    size_t length = 8;
    auto arrayBuffe = Napi::ArrayBuffer::New(env, length);
    EXPECT_NE(arrayBuffe.Data(), nullptr);
    EXPECT_EQ(arrayBuffe.ByteLength(), length);
  }
}

TEST_P(NAPITest, NapiDetachArrayBuffer) {
  if (std::get<0>(GetParam()) == "JSC") {
    GTEST_SKIP() << "JSC does not attach napi_detach_arraybuffer";
  }

  HandleScope hscope(env);
  std::array<uint8_t, 8> external_data = {0, 1, 2, 3, 4, 5, 6, 7};
  ArrayBuffer array_buffer =
      ArrayBuffer::New(env, external_data.data(), external_data.size());
  Uint8Array view = Uint8Array::New(env, external_data.size(), array_buffer, 0);

  EXPECT_EQ(
      napi_detach_arraybuffer_primjs(static_cast<napi_env>(env),
                                     static_cast<napi_value>(array_buffer)),
      napi_ok);

  auto has_zero_byte_length =
      env.RunScript("(function(value) { return value.byteLength === 0; })")
          .As<Function>();
  EXPECT_TRUE(has_zero_byte_length.Call({array_buffer}).ToBoolean());
  EXPECT_TRUE(has_zero_byte_length.Call({view}).ToBoolean());

  auto detached_view_is_inaccessible =
      env.RunScript(
             "(function(view) {"
             "  try {"
             "    var value = view[0];"
             "    view[0] = 99;"
             "    return value === undefined && view[0] === undefined;"
             "  } catch (error) {"
             "    return error instanceof TypeError;"
             "  }"
             "})")
          .As<Function>();
  EXPECT_TRUE(detached_view_is_inaccessible.Call({view}).ToBoolean());

  auto detached_buffer_rejects_new_view =
      env.RunScript(
             "(function(buffer) {"
             "  try {"
             "    new Uint8Array(buffer);"
             "    return false;"
             "  } catch (error) {"
             "    return error instanceof TypeError;"
             "  }"
             "})")
          .As<Function>();
  EXPECT_TRUE(
      detached_buffer_rejects_new_view.Call({array_buffer}).ToBoolean());

  EXPECT_EQ(external_data[0], 0);
  external_data[0] = 42;
  EXPECT_EQ(external_data[0], 42);

  EXPECT_EQ(
      napi_detach_arraybuffer_primjs(static_cast<napi_env>(env),
                                     static_cast<napi_value>(array_buffer)),
      napi_detachable_arraybuffer_expected);

  EXPECT_EQ(
      napi_detach_arraybuffer_primjs(static_cast<napi_env>(env),
                                     static_cast<napi_value>(Object::New(env))),
      napi_arraybuffer_expected);

  // V8 does not treat a SharedArrayBuffer as an ArrayBuffer, as in Node-API.
  napi_status shared_array_buffer_status =
      std::get<0>(GetParam()) == "V8" ? napi_arraybuffer_expected
                                      : napi_detachable_arraybuffer_expected;
  Value shared_array_buffer = env.RunScript("new SharedArrayBuffer(8)");
  EXPECT_EQ(napi_detach_arraybuffer_primjs(
                static_cast<napi_env>(env),
                static_cast<napi_value>(shared_array_buffer)),
            shared_array_buffer_status);
}

TEST_P(NAPITest, ArrayBufferDetachDetachesBuffer) {
  if (std::get<0>(GetParam()) == "JSC") {
    GTEST_SKIP() << "JSC does not attach napi_detach_arraybuffer";
  }

  HandleScope hscope(env);
  std::array<uint8_t, 8> external_data = {};
  ArrayBuffer array_buffer =
      ArrayBuffer::New(env, external_data.data(), external_data.size());

  array_buffer.Detach();

  EXPECT_FALSE(env.IsExceptionPending());
  auto has_zero_byte_length =
      env.RunScript("(function(value) { return value.byteLength === 0; })")
          .As<Function>();
  EXPECT_TRUE(has_zero_byte_length.Call({array_buffer}).ToBoolean());
}

TEST_P(NAPITest, ArrayBufferDetachThrowsWhenAlreadyDetached) {
  if (std::get<0>(GetParam()) == "JSC") {
    GTEST_SKIP() << "JSC does not attach napi_detach_arraybuffer";
  }

  HandleScope hscope(env);
  std::array<uint8_t, 8> external_data = {};
  ArrayBuffer array_buffer =
      ArrayBuffer::New(env, external_data.data(), external_data.size());
  array_buffer.Detach();

  array_buffer.Detach();

  EXPECT_TRUE(env.IsExceptionPending());
  env.GetAndClearPendingException();
}

TEST_P(NAPITest, ArrayBufferDetachDoesNotThrowWithoutEngineSupport) {
  if (std::get<0>(GetParam()) != "JSC") {
    GTEST_SKIP() << "Only JSC lacks napi_detach_arraybuffer";
  }

  HandleScope hscope(env);
  std::array<uint8_t, 8> external_data = {};
  ArrayBuffer array_buffer =
      ArrayBuffer::New(env, external_data.data(), external_data.size());

  array_buffer.Detach();

  EXPECT_FALSE(env.IsExceptionPending());
  EXPECT_EQ(array_buffer.ByteLength(), external_data.size());
}

TEST_P(NAPITest, NapiTypedArrayTest) {
  HandleScope hscope(env);

  // Create a TypedArray from an ArrayBuffer
  size_t length = 8;
  uint8_t* data = new uint8_t[length];
  for (size_t i = 0; i < length; i++) {
    data[i] = static_cast<uint8_t>(i);
  }

  Napi::ArrayBuffer arrayBuffer = Napi::ArrayBuffer::New(
      env, data, length,
      [](napi_env, void* data, void*) { delete[] static_cast<uint8_t*>(data); },
      nullptr);

  Napi::Uint8Array typedArray =
      Napi::Uint8Array::New(env, length, arrayBuffer, 0);

  EXPECT_EQ(typedArray.ByteLength(), length);
  EXPECT_EQ(typedArray.ArrayBuffer(), arrayBuffer);

  for (size_t i = 0; i < length; i++) {
    EXPECT_EQ(typedArray[i], static_cast<uint8_t>(i));
  }

  // Modify the TypedArray and check if the changes are reflected in the
  // ArrayBuffer
  for (size_t i = 0; i < length; i++) {
    typedArray[i] = static_cast<uint8_t>(i * 2);
  }

  uint8_t* arrayData = static_cast<uint8_t*>(arrayBuffer.Data());
  for (size_t i = 0; i < length; i++) {
    EXPECT_EQ(arrayData[i], static_cast<uint8_t>(i * 2));
  }

  {
    void* target_data;
    napi_value ab;

    NAPI_ENV_CALL(get_typedarray_info, static_cast<napi_env>(env),
                  static_cast<napi_value>(typedArray), nullptr, nullptr,
                  &target_data, &ab, nullptr);
    EXPECT_EQ(target_data, data);
    EXPECT_EQ(arrayBuffer, Napi::Value(env, ab));
  }
}

namespace {

struct TSFNData {
  napi_threadsafe_function function = nullptr;
  std::vector<void*> delivered;
  std::vector<void*> discarded;
  int finalizers = 0;
  bool release_in_finalizer = false;
  napi_status finalizer_release = napi_generic_failure;
};

void CallJS(napi_env env, napi_value callback, void* context, void* data) {
  auto* state = static_cast<TSFNData*>(context);
  if (env) {
    state->delivered.push_back(data);
  } else {
    EXPECT_EQ(callback, nullptr);
    state->discarded.push_back(data);
  }
}

void Finalize(napi_env env, void* data, void* context) {
  auto* state = static_cast<TSFNData*>(data);
  EXPECT_EQ(context, state);
  ++state->finalizers;
  if (state->release_in_finalizer) {
    state->finalizer_release = napi_release_threadsafe_function_primjs(
        state->function, napi_tsfn_release);
  }
}

class NAPIThreadSafeFunctionTest : public ::testing::Test {
 public:
  NAPIThreadSafeFunctionTest()
      : env_(napi_new_env()),
        runtime_(LEPUS_NewRuntime()),
        context_(LEPUS_NewContext(runtime_)) {
    auto configuration = napi_create_runtime_configuration();
    napi_runtime_config_foreground_handler(
        configuration,
        [](napi_foreground_cb callback, void* data, void* context) {
          auto* test = static_cast<NAPIThreadSafeFunctionTest*>(context);
          std::lock_guard<std::mutex> lock(test->mutex_);
          test->tasks_.push({callback, data});
        },
        this);
    napi_runtime_config_worker_handler(
        configuration, nullptr,
        [](void* context) {
          auto* test = static_cast<NAPIThreadSafeFunctionTest*>(context);
          if (test->worker_stop_function_) {
            test->worker_stop_status_ = napi_runtime_call_threadsafe_function(
                test->worker_stop_function_, test->worker_stop_data_,
                napi_tsfn_nonblocking);
          }
        },
        nullptr, this);
    napi_attach_runtime_with_configuration(env_, configuration);
    napi_delete_runtime_configuration(configuration);
    napi_attach_quickjs(env_, context_);
  }

  ~NAPIThreadSafeFunctionTest() override {
    CloseEnvironment();
    RunTasks();
  }

 protected:
  TSFNData* Create(size_t threads = 1, size_t queue_size = 0) {
    states_.push_back(std::make_unique<TSFNData>());
    auto* state = states_.back().get();
    EXPECT_EQ(napi_create_threadsafe_function_primjs(
                  env_, nullptr, nullptr, nullptr, queue_size, threads, state,
                  Finalize, state, CallJS, &state->function),
              napi_ok);
    return state;
  }

  TSFNData* CreateLegacy() {
    states_.push_back(std::make_unique<TSFNData>());
    auto* state = states_.back().get();
    EXPECT_EQ(env_->napi_create_threadsafe_function(
                  env_, state, Finalize, state,
                  [](napi_env env, void* context, void* data) {
                    CallJS(env, nullptr, context, data);
                  },
                  &state->function),
              napi_ok);
    return state;
  }

  void CallDuringWorkerStop(napi_threadsafe_function function, void* data) {
    worker_stop_function_ = function;
    worker_stop_data_ = data;
  }

  napi_status WorkerStopStatus() const { return worker_stop_status_; }

  void RunTasks() {
    for (;;) {
      std::pair<napi_foreground_cb, void*> task;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tasks_.empty()) return;
        task = tasks_.front();
        tasks_.pop();
      }
      task.first(task.second);
    }
  }

  void DiscardTasks() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::queue<std::pair<napi_foreground_cb, void*>> empty;
    tasks_.swap(empty);
  }

  void CloseEnvironment() {
    if (!env_) return;
    napi_detach_runtime(env_);
    napi_detach_quickjs(env_);
    napi_free_env(env_);
    LEPUS_FreeContext(context_);
    LEPUS_FreeRuntime(runtime_);
    env_ = nullptr;
  }

  napi_env env_;

 private:
  LEPUSRuntime* runtime_;
  LEPUSContext* context_;
  std::mutex mutex_;
  std::queue<std::pair<napi_foreground_cb, void*>> tasks_;
  std::vector<std::unique_ptr<TSFNData>> states_;
  napi_threadsafe_function worker_stop_function_ = nullptr;
  void* worker_stop_data_ = nullptr;
  napi_status worker_stop_status_ = napi_generic_failure;
};

TEST_F(NAPIThreadSafeFunctionTest, ReleaseDrainsQueueAndFinalizesOnce) {
  auto* state = Create();
  int data[] = {1, 2, 3};
  for (auto& value : data) {
    EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &value,
                                                   napi_tsfn_nonblocking),
              napi_ok);
  }
  EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                    napi_tsfn_release),
            napi_ok);
  RunTasks();
  EXPECT_EQ(state->delivered,
            std::vector<void*>({&data[0], &data[1], &data[2]}));
  EXPECT_TRUE(state->discarded.empty());
  EXPECT_EQ(state->finalizers, 1);
}

#ifdef NAPI_TEST_ASAN
TEST_F(NAPIThreadSafeFunctionTest, LastReleaseFreesNativeHandle) {
  auto* state = Create();
  void* allocation = state->function;
  EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                    napi_tsfn_release),
            napi_ok);
  RunTasks();
  // Query the sanitizer's allocation state without dereferencing the handle.
  EXPECT_NE(__asan_address_is_poisoned(allocation), 0);
  EXPECT_EQ(state->finalizers, 1);
}
#endif

TEST_F(NAPIThreadSafeFunctionTest, AbortPreservesRemainingAcquisition) {
  auto* state = Create(2);
  int payload = 1;
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &payload,
                                                 napi_tsfn_nonblocking),
            napi_ok);
  EXPECT_EQ(
      napi_release_threadsafe_function_primjs(state->function, napi_tsfn_abort),
      napi_ok);
  EXPECT_EQ(napi_acquire_threadsafe_function_primjs(state->function),
            napi_closing);
  RunTasks();
  EXPECT_TRUE(state->delivered.empty());
  EXPECT_EQ(state->discarded, std::vector<void*>({&payload}));
  EXPECT_EQ(state->finalizers, 1);
  void* context = nullptr;
  EXPECT_EQ(
      napi_get_threadsafe_function_context_primjs(state->function, &context),
      napi_ok);
  EXPECT_EQ(context, state);
  EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                    napi_tsfn_release),
            napi_ok);
}

TEST_F(NAPIThreadSafeFunctionTest, ClosingCallReturnsItsAcquisition) {
  auto* state = Create(2);
  EXPECT_EQ(
      napi_release_threadsafe_function_primjs(state->function, napi_tsfn_abort),
      napi_ok);
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, nullptr,
                                                 napi_tsfn_nonblocking),
            napi_closing);
  RunTasks();
  EXPECT_EQ(state->finalizers, 1);
  EXPECT_TRUE(state->delivered.empty());
  EXPECT_TRUE(state->discarded.empty());
}

TEST_F(NAPIThreadSafeFunctionTest, HoldersCanReleaseAfterEnvironmentIsGone) {
  constexpr int kThreads = 8;
  constexpr int kAcquisitions = 16;
  auto* state = Create(kThreads * kAcquisitions);
  CloseEnvironment();
  EXPECT_EQ(state->finalizers, 1);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([state] {
      for (int j = 0; j < kAcquisitions; ++j) {
        EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                          napi_tsfn_release),
                  napi_ok);
      }
    });
  }
  for (auto& thread : threads) thread.join();
}

TEST_F(NAPIThreadSafeFunctionTest, FinalizerCanReleaseLastAcquisition) {
  auto* state = Create();
  state->release_in_finalizer = true;
  CloseEnvironment();
  EXPECT_EQ(state->finalizers, 1);
  EXPECT_EQ(state->finalizer_release, napi_ok);
}

TEST_F(NAPIThreadSafeFunctionTest, PendingTasksAreSafeAfterRuntimeTeardown) {
  auto* state = Create();
  int payload = 1;
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &payload,
                                                 napi_tsfn_nonblocking),
            napi_ok);
  EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                    napi_tsfn_release),
            napi_ok);
  CloseEnvironment();
  EXPECT_EQ(state->discarded, std::vector<void*>({&payload}));
  EXPECT_EQ(state->finalizers, 1);
  RunTasks();
  EXPECT_EQ(state->finalizers, 1);
}

TEST_F(NAPIThreadSafeFunctionTest, HostMayDiscardTasksAfterRuntimeTeardown) {
  auto* state = Create();
  int payload = 1;
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &payload,
                                                 napi_tsfn_nonblocking),
            napi_ok);
  EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                    napi_tsfn_release),
            napi_ok);
  CloseEnvironment();
  DiscardTasks();
  EXPECT_EQ(state->discarded, std::vector<void*>({&payload}));
  EXPECT_EQ(state->finalizers, 1);
}

TEST_F(NAPIThreadSafeFunctionTest, BlockingCallWaitsForQueueCapacity) {
  auto* state = Create(2, 1);
  int data[] = {1, 2};
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &data[0],
                                                 napi_tsfn_nonblocking),
            napi_ok);
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &data[1],
                                                 napi_tsfn_nonblocking),
            napi_queue_full);
  std::promise<void> started;
  std::promise<napi_status> result;
  auto future = result.get_future();
  std::thread thread([&] {
    started.set_value();
    result.set_value(napi_call_threadsafe_function_primjs(
        state->function, &data[1], napi_tsfn_blocking));
    EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                      napi_tsfn_release),
              napi_ok);
  });
  started.get_future().wait();
  EXPECT_EQ(future.wait_for(std::chrono::milliseconds(30)),
            std::future_status::timeout);
  RunTasks();
  bool finished =
      future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  EXPECT_TRUE(finished);
  if (!finished) {
    napi_release_threadsafe_function_primjs(state->function, napi_tsfn_abort);
  }
  thread.join();
  EXPECT_EQ(future.get(), napi_ok);
  if (finished) {
    EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                      napi_tsfn_release),
              napi_ok);
  }
  RunTasks();
  EXPECT_EQ(state->delivered, std::vector<void*>({&data[0], &data[1]}));
  EXPECT_EQ(state->finalizers, 1);
}

TEST_F(NAPIThreadSafeFunctionTest, AbortWakesBlockedProducer) {
  auto* state = Create(2, 1);
  int data[] = {1, 2};
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &data[0],
                                                 napi_tsfn_nonblocking),
            napi_ok);
  std::promise<void> started;
  std::promise<napi_status> result;
  auto future = result.get_future();
  std::thread thread([&] {
    started.set_value();
    result.set_value(napi_call_threadsafe_function_primjs(
        state->function, &data[1], napi_tsfn_blocking));
  });
  started.get_future().wait();
  EXPECT_EQ(future.wait_for(std::chrono::milliseconds(30)),
            std::future_status::timeout);
  EXPECT_EQ(
      napi_release_threadsafe_function_primjs(state->function, napi_tsfn_abort),
      napi_ok);
  bool finished =
      future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  EXPECT_TRUE(finished);
  if (!finished) RunTasks();
  thread.join();
  EXPECT_EQ(future.get(), napi_closing);
  RunTasks();
  EXPECT_EQ(state->discarded, std::vector<void*>({&data[0]}));
  EXPECT_EQ(state->finalizers, 1);
}

TEST_F(NAPIThreadSafeFunctionTest, ContextMayBeNullAndZeroThreadsAreRejected) {
  napi_threadsafe_function function = nullptr;
  EXPECT_EQ(napi_create_threadsafe_function_primjs(
                env_, nullptr, nullptr, nullptr, 0, 0, nullptr, nullptr,
                nullptr, [](napi_env, napi_value, void*, void*) {}, &function),
            napi_invalid_arg);
  EXPECT_EQ(napi_create_threadsafe_function_primjs(
                env_, nullptr, nullptr, nullptr, 0, 1, nullptr, nullptr,
                nullptr, [](napi_env, napi_value, void*, void*) {}, &function),
            napi_ok);
  void* context = &function;
  EXPECT_EQ(napi_get_threadsafe_function_context_primjs(function, &context),
            napi_ok);
  EXPECT_EQ(context, nullptr);
  EXPECT_EQ(napi_get_threadsafe_function_context_primjs(function, nullptr),
            napi_invalid_arg);
  EXPECT_EQ(
      napi_release_threadsafe_function_primjs(function, napi_tsfn_release),
      napi_ok);
  RunTasks();
}

TEST_F(NAPIThreadSafeFunctionTest, FailedCreationDoesNotCallUserFinalizer) {
  TSFNData state;
  auto create = env_->napi_create_threadsafe_function_spec_compliant;
  env_->napi_create_threadsafe_function_spec_compliant =
      [](napi_env, void*, napi_finalize, void*,
         napi_threadsafe_function_call_js, size_t, size_t,
         napi_threadsafe_function*) { return napi_generic_failure; };
  napi_status status = napi_create_threadsafe_function_primjs(
      env_, nullptr, nullptr, nullptr, 0, 1, &state, Finalize, &state, CallJS,
      &state.function);
  env_->napi_create_threadsafe_function_spec_compliant = create;
  EXPECT_EQ(status, napi_generic_failure);
  EXPECT_EQ(state.function, nullptr);
  EXPECT_EQ(state.finalizers, 0);
}

#ifdef ENABLE_CODECACHE
TEST_F(NAPIThreadSafeFunctionTest, RuntimeShutdownWakesItsBlockedWorker) {
  auto* state = Create(2, 1);
  int data[] = {1, 2};
  EXPECT_EQ(napi_call_threadsafe_function_primjs(state->function, &data[0],
                                                 napi_tsfn_nonblocking),
            napi_ok);
  std::promise<void> started;
  std::promise<napi_status> result;
  auto future = result.get_future();
  ASSERT_EQ(env_->napi_post_worker_task(
                env_,
                [&] {
                  started.set_value();
                  result.set_value(napi_call_threadsafe_function_primjs(
                      state->function, &data[1], napi_tsfn_blocking));
                }),
            napi_ok);
  started.get_future().wait();
  EXPECT_EQ(future.wait_for(std::chrono::milliseconds(30)),
            std::future_status::timeout);
  CloseEnvironment();
  EXPECT_EQ(future.get(), napi_closing);
  EXPECT_EQ(state->finalizers, 1);
  EXPECT_EQ(state->discarded, std::vector<void*>({&data[0]}));
  EXPECT_EQ(napi_release_threadsafe_function_primjs(state->function,
                                                    napi_tsfn_release),
            napi_ok);
}
#endif

class NAPILegacyThreadSafeFunctionTest : public NAPIThreadSafeFunctionTest {};

TEST_F(NAPILegacyThreadSafeFunctionTest, NormalCallContextAndExplicitDelete) {
  auto* state = CreateLegacy();
  int payload = 1;
  void* context = nullptr;
  EXPECT_EQ(
      napi_runtime_get_threadsafe_function_context(state->function, &context),
      napi_ok);
  EXPECT_EQ(context, state);
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, &payload,
                                                  napi_tsfn_nonblocking),
            napi_ok);
  RunTasks();
  EXPECT_EQ(state->delivered, std::vector<void*>({&payload}));
  EXPECT_EQ(state->finalizers, 0);
  EXPECT_EQ(napi_runtime_delete_threadsafe_function(state->function), napi_ok);
#ifdef NAPI_TEST_ASAN
  EXPECT_NE(__asan_address_is_poisoned(state->function), 0);
#endif
  RunTasks();
  EXPECT_EQ(state->finalizers, 1);
  EXPECT_TRUE(state->discarded.empty());
}

TEST_F(NAPILegacyThreadSafeFunctionTest, BlockingCallWaitsForJSExecution) {
  auto* state = CreateLegacy();
  int payload = 1;
  std::promise<void> started;
  std::promise<napi_status> result;
  auto future = result.get_future();
  std::thread thread([&] {
    started.set_value();
    result.set_value(napi_runtime_call_threadsafe_function(
        state->function, &payload, napi_tsfn_blocking));
  });
  started.get_future().wait();
  EXPECT_EQ(future.wait_for(std::chrono::milliseconds(30)),
            std::future_status::timeout);
  RunTasks();
  bool finished =
      future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  EXPECT_TRUE(finished);
  if (!finished) CloseEnvironment();
  thread.join();
  EXPECT_EQ(future.get(), napi_ok);
  EXPECT_EQ(state->delivered, std::vector<void*>({&payload}));
  EXPECT_EQ(napi_runtime_delete_threadsafe_function(state->function), napi_ok);
  RunTasks();
  EXPECT_EQ(state->finalizers, 1);
}

TEST_F(NAPILegacyThreadSafeFunctionTest,
       TeardownDrainsQueueAndKeepsNativeHandle) {
  auto* state = CreateLegacy();
  int payload = 1;
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, &payload,
                                                  napi_tsfn_nonblocking),
            napi_ok);
  CloseEnvironment();
  EXPECT_EQ(state->delivered, std::vector<void*>({&payload}));
  EXPECT_TRUE(state->discarded.empty());
  EXPECT_EQ(state->finalizers, 1);
#ifdef NAPI_TEST_ASAN
  EXPECT_EQ(__asan_address_is_poisoned(state->function), 0);
#endif
  void* context = nullptr;
  EXPECT_EQ(
      napi_runtime_get_threadsafe_function_context(state->function, &context),
      napi_ok);
  EXPECT_EQ(context, state);
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, nullptr,
                                                  napi_tsfn_nonblocking),
            napi_closing);
  EXPECT_EQ(napi_runtime_delete_threadsafe_function(state->function), napi_ok);
  DiscardTasks();
}

TEST_F(NAPILegacyThreadSafeFunctionTest, ReleasePreservesStatusesAndOwnership) {
  auto* state = CreateLegacy();
  int payload = 1;
  EXPECT_EQ(napi_runtime_acquire_threadsafe_function(state->function), napi_ok);
  EXPECT_EQ(napi_runtime_release_threadsafe_function(state->function,
                                                     napi_tsfn_release),
            napi_ok);
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, &payload,
                                                  napi_tsfn_nonblocking),
            napi_ok);
  EXPECT_EQ(napi_runtime_release_threadsafe_function(state->function,
                                                     napi_tsfn_release),
            napi_ok);
  EXPECT_EQ(napi_runtime_acquire_threadsafe_function(state->function),
            napi_closing);
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, nullptr,
                                                  napi_tsfn_nonblocking),
            napi_closing);
  EXPECT_EQ(napi_runtime_release_threadsafe_function(state->function,
                                                     napi_tsfn_release),
            napi_invalid_arg);
  RunTasks();
  EXPECT_EQ(state->finalizers, 1);
#ifdef NAPI_TEST_ASAN
  EXPECT_EQ(__asan_address_is_poisoned(state->function), 0);
#endif
  EXPECT_EQ(napi_runtime_delete_threadsafe_function(state->function), napi_ok);
}

TEST_F(NAPILegacyThreadSafeFunctionTest,
       AbortPreservesQueuedJSAndReturnStatuses) {
  auto* state = CreateLegacy();
  int payload = 1;
  EXPECT_EQ(napi_runtime_acquire_threadsafe_function(state->function), napi_ok);
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, &payload,
                                                  napi_tsfn_nonblocking),
            napi_ok);
  EXPECT_EQ(napi_runtime_release_threadsafe_function(state->function,
                                                     napi_tsfn_abort),
            napi_ok);
  EXPECT_EQ(napi_runtime_acquire_threadsafe_function(state->function),
            napi_closing);
  EXPECT_EQ(napi_runtime_call_threadsafe_function(state->function, nullptr,
                                                  napi_tsfn_nonblocking),
            napi_closing);
  EXPECT_EQ(napi_runtime_release_threadsafe_function(state->function,
                                                     napi_tsfn_release),
            napi_invalid_arg);
  RunTasks();
  EXPECT_EQ(state->delivered, std::vector<void*>({&payload}));
  EXPECT_TRUE(state->discarded.empty());
  EXPECT_EQ(state->finalizers, 1);
  EXPECT_EQ(napi_runtime_delete_threadsafe_function(state->function), napi_ok);
}

#ifdef ENABLE_CODECACHE
TEST_F(NAPILegacyThreadSafeFunctionTest,
       WorkerStopCanQueueCleanupBeforeFinalizing) {
  auto* state = CreateLegacy();
  int payload = 1;
  CallDuringWorkerStop(state->function, &payload);
  std::promise<void> started;
  ASSERT_EQ(env_->napi_post_worker_task(env_, [&] { started.set_value(); }),
            napi_ok);
  started.get_future().wait();
  CloseEnvironment();
  EXPECT_EQ(WorkerStopStatus(), napi_ok);
  EXPECT_EQ(state->delivered, std::vector<void*>({&payload}));
  EXPECT_TRUE(state->discarded.empty());
  EXPECT_EQ(state->finalizers, 1);
  EXPECT_EQ(napi_runtime_delete_threadsafe_function(state->function), napi_ok);
  DiscardTasks();
}
#endif

TEST_F(NAPILegacyThreadSafeFunctionTest,
       ConcurrentWorkerCallDuringDeleteDoesNotUAF) {
  for (int iter = 0; iter < 20; ++iter) {
    auto* state = CreateLegacy();
    napi_threadsafe_function tsfn = state->function;
    std::atomic<bool> start{false};
    std::atomic<bool> stop{false};
    int payload = iter;

    std::thread worker([&] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      while (!stop.load(std::memory_order_relaxed)) {
        void* ctx = nullptr;
        napi_runtime_get_threadsafe_function_context(tsfn, &ctx);
        napi_status st = napi_runtime_call_threadsafe_function(
            tsfn, &payload, napi_tsfn_nonblocking);
        if (st == napi_closing) {
          break;
        }
      }
    });

    start.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    EXPECT_EQ(napi_runtime_delete_threadsafe_function(tsfn), napi_ok);
    EXPECT_EQ(napi_runtime_delete_threadsafe_function(tsfn), napi_invalid_arg);
    stop.store(true, std::memory_order_release);
    worker.join();
    RunTasks();
  }
}

#ifdef JS_ENGINE_QJS
TEST(NAPICollectedWeakRefTest, QuickJSRefAndUnrefAfterCollectionReturnZero) {
  LEPUSRuntime* rt = LEPUS_NewRuntime();
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  napi_env env = napi_new_env();
  napi_attach_quickjs(env, ctx);

  napi_ref weak_ref = nullptr;
  {
    Napi::HandleScope hscope((Napi::Env(env)));
    Napi::Object obj = Napi::Object::New(Napi::Env(env));
    ASSERT_EQ(env->napi_create_reference(env, obj, 0, &weak_ref), napi_ok);
  }
  LEPUS_RunGC(rt);

  {
    Napi::HandleScope hscope((Napi::Env(env)));
    napi_value val = nullptr;
    ASSERT_EQ(env->napi_get_reference_value(env, weak_ref, &val), napi_ok);
    EXPECT_EQ(val, nullptr);
    uint32_t count = 99;
    EXPECT_EQ(env->napi_reference_ref(env, weak_ref, &count), napi_ok);
    EXPECT_EQ(count, 0u);
    EXPECT_EQ(env->napi_reference_unref(env, weak_ref, &count),
              napi_generic_failure);
    EXPECT_EQ(env->napi_delete_reference(env, weak_ref), napi_ok);
  }

  napi_detach_quickjs(env);
  napi_free_env(env);
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}
#endif

#ifdef JS_ENGINE_JSC
extern "C" JS_EXPORT void JSSynchronousGarbageCollectForDebugging(JSContextRef);

TEST(NAPIJSCLifecycleTest, FinalizerDeferredOutOfGCAndTeardownBlocksJS) {
  struct FinalizerState {
    int finalizer_calls = 0;
    int js_calls_succeeded = 0;
    napi_status teardown_js_status = napi_ok;
    bool teardown_read_ok = false;
    bool in_gc_call = false;
    bool ran_during_gc_call = false;
  };

  // Part 1: Deferred out of JSC collector stack until outermost ContextScope
  // closes, while protecting returned napi_value outputs.
  {
    JSGlobalContextRef jsc_ctx = JSGlobalContextCreate(nullptr);
    napi_env env = napi_new_env();
    napi_attach_jsc(env, jsc_ctx);
    FinalizerState state;

    auto create_unreachable = [&]() {
      napi_value ext = nullptr;
      ASSERT_EQ(env->napi_create_external(
                    env, &state,
                    [](napi_env env, void* data, void*) {
                      auto* st = static_cast<FinalizerState*>(data);
                      ++st->finalizer_calls;
                      if (st->in_gc_call) st->ran_during_gc_call = true;
                      const char* code = "({ ok: 40 + 2 }).ok";
                      napi_value res = nullptr;
                      if (env->napi_run_script(env, code, strlen(code), "",
                                               &res) == napi_ok) {
                        ++st->js_calls_succeeded;
                      }
                    },
                    nullptr, &ext),
                napi_ok);
    };
    for (int i = 0; i < 32; ++i) create_unreachable();

    napi_context_scope cscope = nullptr;
    ASSERT_EQ(env->napi_open_context_scope(env, &cscope), napi_ok);
    state.in_gc_call = true;
    JSSynchronousGarbageCollectForDebugging(jsc_ctx);
    state.in_gc_call = false;
    EXPECT_FALSE(state.ran_during_gc_call);
    EXPECT_EQ(env->napi_close_context_scope(env, cscope), napi_ok_legacy);
    if (state.finalizer_calls > 0) {
      EXPECT_EQ(state.js_calls_succeeded, state.finalizer_calls);
    }

    napi_detach_jsc(env);
    napi_free_env(env);
    JSGlobalContextRelease(jsc_ctx);
  }

  // Part 2: Teardown finalizer runs native cleanup but blocks JS execution.
  {
    JSGlobalContextRef jsc_ctx = JSGlobalContextCreate(nullptr);
    napi_env env = napi_new_env();
    napi_attach_jsc(env, jsc_ctx);
    FinalizerState state;
    napi_value ext = nullptr;
    ASSERT_EQ(env->napi_create_external(
                  env, &state,
                  [](napi_env env, void* data, void*) {
                    auto* st = static_cast<FinalizerState*>(data);
                    ++st->finalizer_calls;
                    napi_value str = nullptr;
                    st->teardown_js_status =
                        env->napi_create_string_utf8(env, "1+1", 3, &str);
                    napi_value undef = nullptr;
                    napi_valuetype type = napi_object;
                    if (env->napi_get_undefined(env, &undef) == napi_ok &&
                        env->napi_typeof(env, undef, &type) == napi_ok &&
                        type == napi_undefined) {
                      st->teardown_read_ok = true;
                    }
                  },
                  nullptr, &ext),
              napi_ok);
    // Keep 'ext' protected until detach so finalizer runs on the teardown path.
    JSValueProtect(jsc_ctx, napi_js_value_to_jsc_value(env, ext));

    napi_detach_jsc(env);
    EXPECT_EQ(state.finalizer_calls, 1);
    EXPECT_EQ(state.teardown_js_status, napi_closing);
    // Read-only accessors stay usable from teardown finalizers.
    EXPECT_TRUE(state.teardown_read_ok);

    napi_free_env(env);
    JSGlobalContextRelease(jsc_ctx);
  }
}

TEST(NAPIJSCLifecycleTest,
     FunctionAndConstructorGCInsideContextScopeDoesNotUAF) {
  {
    JSGlobalContextRef jsc_ctx = JSGlobalContextCreate(nullptr);
    napi_env env = napi_new_env();
    napi_attach_jsc(env, jsc_ctx);

    for (int i = 0; i < 64; ++i) {
      napi_value fn = nullptr;
      ASSERT_EQ(env->napi_create_function(
                    env, "tmpFn", NAPI_AUTO_LENGTH,
                    [](napi_env env, napi_callback_info) -> napi_value {
                      napi_value undef = nullptr;
                      env->napi_get_undefined(env, &undef);
                      return undef;
                    },
                    nullptr, &fn),
                napi_ok);

      napi_class cls = nullptr;
      ASSERT_EQ(env->napi_define_class(
                    env, "TmpClass", NAPI_AUTO_LENGTH,
                    [](napi_env, napi_callback_info info) -> napi_value {
                      return nullptr;
                    },
                    nullptr, 0, nullptr, nullptr, &cls),
                napi_ok);
      ASSERT_EQ(env->napi_release_class(env, cls), napi_ok);
    }

    napi_context_scope cscope = nullptr;
    ASSERT_EQ(env->napi_open_context_scope(env, &cscope), napi_ok);
    JSSynchronousGarbageCollectForDebugging(jsc_ctx);
    EXPECT_EQ(env->napi_close_context_scope(env, cscope), napi_ok_legacy);

    napi_detach_jsc(env);
    napi_free_env(env);
    JSGlobalContextRelease(jsc_ctx);
  }

  // Also verify retained Function / Constructor objects invoked after env
  // teardown safely report released env instead of touching freed data.
  {
    JSGlobalContextRef jsc_ctx = JSGlobalContextCreate(nullptr);
    napi_env env = napi_new_env();
    napi_attach_jsc(env, jsc_ctx);

    napi_value fn = nullptr;
    ASSERT_EQ(
        env->napi_create_function(
            env, "postDetachFn", NAPI_AUTO_LENGTH,
            [](napi_env, napi_callback_info) -> napi_value { return nullptr; },
            nullptr, &fn),
        napi_ok);
    JSObjectRef js_fn =
        JSValueToObject(jsc_ctx, napi_js_value_to_jsc_value(env, fn), nullptr);
    JSValueProtect(jsc_ctx, js_fn);

    napi_class cls = nullptr;
    ASSERT_EQ(
        env->napi_define_class(
            env, "PostDetachCls", NAPI_AUTO_LENGTH,
            [](napi_env, napi_callback_info) -> napi_value { return nullptr; },
            nullptr, 0, nullptr, nullptr, &cls),
        napi_ok);
    napi_value ctor_val = nullptr;
    ASSERT_EQ(env->napi_class_get_function(env, cls, &ctor_val), napi_ok);
    JSObjectRef js_ctor = JSValueToObject(
        jsc_ctx, napi_js_value_to_jsc_value(env, ctor_val), nullptr);
    JSValueProtect(jsc_ctx, js_ctor);
    ASSERT_EQ(env->napi_release_class(env, cls), napi_ok);

    napi_detach_jsc(env);
    napi_free_env(env);

    JSValueRef exc = nullptr;
    EXPECT_EQ(JSObjectCallAsFunction(jsc_ctx, js_fn, nullptr, 0, nullptr, &exc),
              nullptr);
    EXPECT_NE(exc, nullptr);

    exc = nullptr;
    EXPECT_EQ(JSObjectCallAsConstructor(jsc_ctx, js_ctor, 0, nullptr, &exc),
              nullptr);
    EXPECT_NE(exc, nullptr);

    exc = nullptr;
    JSObjectRef dummy = JSObjectMake(jsc_ctx, nullptr, nullptr);
    EXPECT_FALSE(JSValueIsInstanceOfConstructor(jsc_ctx, dummy, js_ctor, &exc));

    JSValueUnprotect(jsc_ctx, js_ctor);
    JSValueUnprotect(jsc_ctx, js_fn);
    JSSynchronousGarbageCollectForDebugging(jsc_ctx);
    JSGlobalContextRelease(jsc_ctx);
  }

  // Deleting a napi_wrap result reference while the JS object is still alive
  // must keep the weak callback attached so the user finalizer runs at GC time
  // rather than leaking until environment teardown.
  {
    JSGlobalContextRef jsc_ctx = JSGlobalContextCreate(nullptr);
    napi_env env = napi_new_env();
    napi_attach_jsc(env, jsc_ctx);

    int wrap_finalizers = 0;
    auto create_and_drop_wrapped = [&]() {
      napi_value obj = nullptr;
      ASSERT_EQ(env->napi_create_object(env, &obj), napi_ok);
      napi_ref wrap_ref = nullptr;
      ASSERT_EQ(
          env->napi_wrap_spec_compliant(
              env, obj, &wrap_finalizers,
              [](napi_env, void* data, void*) { ++*static_cast<int*>(data); },
              nullptr, &wrap_ref),
          napi_ok);
      ASSERT_NE(wrap_ref, nullptr);
      JSObjectRef raw_obj = JSValueToObject(
          jsc_ctx, napi_js_value_to_jsc_value(env, obj), nullptr);
      JSValueProtect(jsc_ctx, raw_obj);
      ASSERT_EQ(env->napi_delete_reference(env, wrap_ref), napi_ok);
      JSValueUnprotect(jsc_ctx, raw_obj);
    };
    for (int i = 0; i < 64; ++i) {
      create_and_drop_wrapped();
    }
    const char* churn = "for (let i = 0; i < 1000; ++i) ({ i });";
    napi_value unused = nullptr;
    ASSERT_EQ(env->napi_run_script(env, churn, strlen(churn), "", &unused),
              napi_ok);

    napi_context_scope cscope = nullptr;
    ASSERT_EQ(env->napi_open_context_scope(env, &cscope), napi_ok);
    JSSynchronousGarbageCollectForDebugging(jsc_ctx);
    EXPECT_EQ(env->napi_close_context_scope(env, cscope), napi_ok_legacy);
    EXPECT_GT(wrap_finalizers, 0);

    napi_detach_jsc(env);
    EXPECT_EQ(wrap_finalizers, 64);
    napi_free_env(env);
    JSGlobalContextRelease(jsc_ctx);
  }
}

// JSC only reports the death of the hidden NativeInfo holder that N-API stores
// on an object. Weak references must follow the object itself.
class NAPIJSCWeakReferenceTest : public ::testing::Test {
 protected:
  static constexpr int kCount = 512;

  void SetUp() override {
    jsc_ctx_ = JSGlobalContextCreate(nullptr);
    env_ = napi_new_env();
    napi_attach_jsc(env_, jsc_ctx_);
  }

  void TearDown() override {
    napi_detach_jsc(env_);
    napi_free_env(env_);
    JSGlobalContextRelease(jsc_ctx_);
  }

  napi_value Run(const char* code) {
    napi_value result = nullptr;
    EXPECT_EQ(env_->napi_run_script(env_, code, strlen(code), "", &result),
              napi_ok);
    return result;
  }

  // Creates kCount unreachable objects, each with a weak reference and a
  // finalizer, by calling the JS function `create`.
  void CreateWeakReferences(napi_value create, bool retain_holders = false) {
    JSStringRef holder_key =
        JSStringCreateWithUTF8CString("@#finalizerInfoMagicProp@#");
    for (int i = 0; i < kCount; ++i) {
      napi_value object = nullptr;
      ASSERT_EQ(
          env_->napi_call_function(env_, nullptr, create, 0, nullptr, &object),
          napi_ok);
      ASSERT_EQ(env_->napi_create_reference(env_, object, 0, &refs_[i]),
                napi_ok);
      ASSERT_EQ(
          env_->napi_add_finalizer(
              env_, object, &finalized_,
              [](napi_env, void* data, void*) { ++*static_cast<int*>(data); },
              nullptr, nullptr),
          napi_ok);
      if (retain_holders) {
        JSValueRef holder = JSObjectGetProperty(
            jsc_ctx_,
            JSValueToObject(jsc_ctx_, napi_js_value_to_jsc_value(env_, object),
                            nullptr),
            holder_key, nullptr);
        ASSERT_TRUE(JSValueIsObject(jsc_ctx_, holder));
        JSValueProtect(jsc_ctx_, holder);
      }
    }
    JSStringRelease(holder_key);
  }

  // Collects garbage and returns how many weak references were cleared. JSC
  // scans the stack conservatively, so a few objects may survive.
  int CollectAndCountCleared() {
    Run("for (let i = 0; i < 1000; ++i) ({ i });");
    JSSynchronousGarbageCollectForDebugging(jsc_ctx_);
    int cleared = 0;
    for (napi_ref ref : refs_) {
      napi_value value = nullptr;
      EXPECT_EQ(env_->napi_get_reference_value(env_, ref, &value), napi_ok);
      uint32_t count = 99;
      EXPECT_EQ(env_->napi_reference_ref(env_, ref, &count), napi_ok);
      EXPECT_EQ(count, value == nullptr ? 0u : 1u);
      if (value == nullptr) {
        ++cleared;
        continue;
      }
      // A returned value must be usable, as when promoting a weak reference.
      napi_ref strong = nullptr;
      EXPECT_EQ(env_->napi_create_reference(env_, value, 1, &strong), napi_ok);
      EXPECT_EQ(env_->napi_delete_reference(env_, strong), napi_ok);
    }
    return cleared;
  }

  JSGlobalContextRef jsc_ctx_ = nullptr;
  napi_env env_ = nullptr;
  napi_ref refs_[kCount] = {};
  int finalized_ = 0;
};

TEST_F(NAPIJSCWeakReferenceTest, PrototypeWithReferenceDoesNotKeepValueStale) {
  napi_value proto = Run("globalThis.proto = {}; proto");
  napi_ref proto_ref = nullptr;
  ASSERT_EQ(env_->napi_create_reference(env_, proto, 1, &proto_ref), napi_ok);

  CreateWeakReferences(Run("() => Object.create(proto)"));
  EXPECT_GT(CollectAndCountCleared(), kCount / 2);
  EXPECT_GT(finalized_, kCount / 2);
}

TEST_F(NAPIJSCWeakReferenceTest, RetainedHolderDoesNotKeepValueStale) {
  CreateWeakReferences(Run("() => ({})"), true);
  EXPECT_GT(CollectAndCountCleared(), kCount / 2);
}

TEST_F(NAPIJSCWeakReferenceTest, SharedHolderDoesNotKeepValueStale) {
  napi_value proto = Run("globalThis.proto = {}; proto");
  napi_ref proto_ref = nullptr;
  ASSERT_EQ(env_->napi_create_reference(env_, proto, 1, &proto_ref), napi_ok);

  // Neither object accepts a holder of its own. The failed attempt must not
  // leave an exception behind.
  CreateWeakReferences(
      Run("let n = 0; () => ++n % 2 ? "
          "Object.preventExtensions(Object.create(proto))"
          "                         : new Proxy(proto, {})"));
  bool pending = true;
  EXPECT_EQ(env_->napi_is_exception_pending(env_, &pending), napi_ok);
  EXPECT_FALSE(pending);
  EXPECT_GT(CollectAndCountCleared(), kCount / 2);
}

TEST_F(NAPIJSCWeakReferenceTest, ReferenceSwitchesBetweenWeakAndStrong) {
  CreateWeakReferences(Run("() => ({})"));
  for (napi_ref ref : refs_) {
    uint32_t count = 0;
    ASSERT_EQ(env_->napi_reference_ref(env_, ref, &count), napi_ok);
    if (count == 0) continue;  // Already collected.
    ASSERT_EQ(env_->napi_reference_unref(env_, ref, &count), napi_ok);
    ASSERT_EQ(count, 0u);
    ASSERT_EQ(env_->napi_reference_ref(env_, ref, &count), napi_ok);
  }
  int cleared = 0;
  for (int i = 0; i < 2; ++i) {
    JSSynchronousGarbageCollectForDebugging(jsc_ctx_);
    int null_values = 0;
    for (napi_ref ref : refs_) {
      napi_value value = nullptr;
      ASSERT_EQ(env_->napi_get_reference_value(env_, ref, &value), napi_ok);
      null_values += value == nullptr;
    }
    // Strong references keep every remaining target alive.
    if (i == 0) cleared = null_values;
    EXPECT_EQ(null_values, cleared);
  }
  EXPECT_LT(cleared, kCount);
  EXPECT_EQ(finalized_, cleared);
}

TEST_F(NAPIJSCWeakReferenceTest, WrapIsNotInheritedFromPrototype) {
  napi_value base = Run("globalThis.base = {}; base");
  napi_value derived = Run("globalThis.derived = Object.create(base); derived");
  int base_data = 0;
  int derived_data = 0;
  void* data = nullptr;
  ASSERT_EQ(env_->napi_wrap_spec_compliant(env_, base, &base_data, nullptr,
                                           nullptr, nullptr),
            napi_ok);
  EXPECT_EQ(env_->napi_unwrap_spec_compliant(env_, derived, &data),
            napi_invalid_arg);
  ASSERT_EQ(env_->napi_wrap_spec_compliant(env_, derived, &derived_data,
                                           nullptr, nullptr, nullptr),
            napi_ok);
  ASSERT_EQ(env_->napi_unwrap_spec_compliant(env_, derived, &data), napi_ok);
  EXPECT_EQ(data, &derived_data);
  ASSERT_EQ(env_->napi_unwrap_spec_compliant(env_, base, &data), napi_ok);
  EXPECT_EQ(data, &base_data);
}

// Draining N finalizers queued by one GC must cost O(N): every finalized
// delete_self reference cancels its own queue entry from ~RefBase.
TEST(NAPIJSCLifecycleTest, DrainManyFinalizersFromOneGCIsLinear) {
  auto drain_ms = [](int count, int* finalized) {
    JSGlobalContextRef jsc_ctx = JSGlobalContextCreate(nullptr);
    napi_env env = napi_new_env();
    napi_attach_jsc(env, jsc_ctx);
    *finalized = 0;

    napi_context_scope cscope = nullptr;
    EXPECT_EQ(env->napi_open_context_scope(env, &cscope), napi_ok);
    for (int i = 0; i < count; ++i) {
      napi_value ext = nullptr;
      EXPECT_EQ(
          env->napi_create_external(
              env, finalized,
              [](napi_env, void* data, void*) { ++*static_cast<int*>(data); },
              nullptr, &ext),
          napi_ok);
    }
    JSSynchronousGarbageCollectForDebugging(jsc_ctx);
    auto start = std::chrono::steady_clock::now();
    env->napi_close_context_scope(env, cscope);
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start)
                    .count();

    napi_detach_jsc(env);
    napi_free_env(env);
    JSGlobalContextRelease(jsc_ctx);
    return ms;
  };

  int small_finalized = 0;
  int large_finalized = 0;
  constexpr int kSmall = 4096;
  constexpr int kLarge = kSmall * 8;
  double small_ms = drain_ms(kSmall, &small_finalized);
  double large_ms = drain_ms(kLarge, &large_finalized);
  EXPECT_EQ(small_finalized, kSmall);
  EXPECT_EQ(large_finalized, kLarge);
  // 8x the work: ~8x when linear, ~64x when quadratic.
  EXPECT_LT(large_ms, small_ms * 24 + 20)
      << small_ms << "ms vs " << large_ms << "ms";
}
#endif

}  // namespace
