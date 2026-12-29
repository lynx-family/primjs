/*
 * QuickJS Javascript Engine
 *
 * Copyright (c) 2017-2019 Fabrice Bellard
 * Copyright (c) 2017-2019 Charlie Gordon
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use,
 * copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following
 * conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */
// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifdef ENABLE_QUICKJS_DEBUGGER

#include "inspector/debugger/debugger.h"

#include <assert.h>

#include "gc/trace-gc.h"
#include "inspector/debugger/debugger_breakpoint.h"
#include "inspector/debugger/debugger_callframe.h"
#include "inspector/debugger/debugger_properties.h"
#include "inspector/debugger/debugger_queue.h"
#include "inspector/debugger_inner.h"
#include "inspector/interface.h"
#include "inspector/protocols.h"
#include "inspector/runtime/runtime.h"
extern "C" {
#include "quickjs/include/libunicode.h"
}
#include "quickjs/include/libregexp.h"

typedef struct DebuggerParams DebuggerParams;
char *FindDebuggerMagicContent(LEPUSContext *ctx, char *content1, char *name1,
                               uint8_t multi_line);
QJS_HIDE JSProperty *add_property(LEPUSContext *ctx, LEPUSObject *p,
                                  JSAtom prop, int prop_flags);

struct LEPUSDebuggerInfo *GetDebuggerInfo(LEPUSContext *ctx) {
  return ctx->debugger_info;
}

void *GetDebuggerInfoOpaque(LEPUSDebuggerInfo *info) {
  return info ? info->opaque : NULL;
}

void SetDebuggerInfoOpaque(LEPUSDebuggerInfo *info, void *opaque) {
  if (info) {
    info->opaque = opaque;
  }
}

struct qjs_queue *GetDebuggerMessageQueue(LEPUSDebuggerInfo *info) {
  return info ? info->message_queue : nullptr;
}

void SetDebuggerSourceCode(LEPUSContext *ctx, char *source_code) {
  if (ctx->debugger_info) {
    LEPUS_HeapObjStore(
        ctx, &ctx->debugger_info->source_code,
        lepus_strndup(ctx, (const char *)source_code,
                      strlen((char *)source_code) + 1, ALLOC_TAG_WITHOUT_PTR));
    strcpy(ctx->debugger_info->source_code, source_code);
  }
  return;
}

QJS_STATIC uint8_t AddToFunctionBytecodeList(LEPUSContext *ctx,
                                             LEPUSFunctionBytecode *b,
                                             LEPUSFunctionBytecode **&list,
                                             uint32_t *use_size,
                                             uint32_t &total_size) {
  const uint32_t size = 50;
  if (*use_size >= total_size) {
    list = static_cast<LEPUSFunctionBytecode **>(lepus_realloc(
        ctx, list, sizeof(LEPUSFunctionBytecode *) * (total_size + size),
        ALLOC_TAG_WITHOUT_PTR));
    if (list) {
      total_size += size;
    } else {
      *use_size = 0;
      return 0;
    }
  }
  list[*use_size] = b;
  *use_size += 1;
  return 1;
}

QJS_HIDE void AddFunctionBytecode(LEPUSContext *ctx, LEPUSValue obj,
                                  LEPUSFunctionBytecode **&list,
                                  uint32_t *use_size, uint32_t &total_size) {
  int64_t tag = LEPUS_VALUE_GET_NORM_TAG(obj);
  switch (tag) {
    case LEPUS_TAG_FUNCTION_BYTECODE: {
      LEPUSFunctionBytecode *b =
          static_cast<LEPUSFunctionBytecode *>(LEPUS_VALUE_GET_PTR(obj));
      if (!AddToFunctionBytecodeList(ctx, b, list, use_size, total_size)) {
        if (!ctx->rt->gc_enable) lepus_free(ctx, list);
        list = NULL;
        return;
      }
      for (int i = 0; i < b->cpool_count; i++) {
        AddFunctionBytecode(ctx, b->cpool[i], list, use_size, total_size);
      }
      break;
    }
    case LEPUS_TAG_MODULE: {
      LEPUSModuleDef *m =
          static_cast<LEPUSModuleDef *>(LEPUS_VALUE_GET_PTR(obj));
      AddFunctionBytecode(ctx, m->func_obj, list, use_size, total_size);
      break;
    }
    case LEPUS_TAG_OBJECT: {
      LEPUSObject *p = LEPUS_VALUE_GET_OBJ(obj);
      uint32_t i, len;
      JSShape *sh;
      JSShapeProperty *pr;
      LEPUSValue val;
      int pass;
      BOOL is_template;
      JSAtom atom;

      if (p->class_id == JS_CLASS_ARRAY) {
        if (!p->extensible) {
          is_template = TRUE;
        } else {
          is_template = FALSE;
        }
        if (lepus_get_length32(ctx, &len, obj)) {
          break;
        };
        for (i = 0; i < len; i++) {
          val = LEPUS_GetPropertyUint32(ctx, obj, i);
          if (LEPUS_IsException(val)) break;
          AddFunctionBytecode(ctx, val, list, use_size, total_size);
          if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, val);
        }
        if (is_template) {
          val = LEPUS_GetPropertyInternal(ctx, obj, JS_ATOM_raw, obj, 0);
          if (LEPUS_IsException(val)) break;
          AddFunctionBytecode(ctx, val, list, use_size, total_size);
          if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, val);
        }
      } else {
        sh = p->shape;
        for (pass = 0; pass < 2; pass++) {
          for (i = 0, pr = get_shape_prop(sh); i < sh->prop_count; i++, pr++) {
            atom = pr->atom;
            if (atom != JS_ATOM_NULL && JS_AtomIsString(ctx, atom) &&
                (pr->flags & LEPUS_PROP_ENUMERABLE)) {
              if (pr->flags & LEPUS_PROP_TMASK) {
                LEPUS_ThrowTypeError(ctx,
                                     "only value properties are supported");
                break;
              }
              if (pass != 0) {
                LEPUSValue value = ctx->rt->gc_enable ? p->gc_prop[i].u.value
                                                      : p->prop[i].u.value;
                AddFunctionBytecode(ctx, value, list, use_size, total_size);
              }
            }
          }
        }
      }
      break;
    }
    default: {
      break;
    }
  }
}

// get all the functionbytecode for lepusng debugger encode
LEPUSFunctionBytecode **GetDebuggerAllFunction(LEPUSContext *ctx,
                                               LEPUSValue top_level_function,
                                               uint32_t *use_size) {
  *use_size = 0;
  uint32_t total_size = 50;
  LEPUSFunctionBytecode **all_functions = static_cast<LEPUSFunctionBytecode **>(
      lepus_mallocz(ctx, sizeof(LEPUSFunctionBytecode *) * total_size,
                    ALLOC_TAG_WITHOUT_PTR));
  HandleScope func_scope(ctx, &all_functions, HANDLE_TYPE_HEAP_OBJ);
  if (all_functions) {
    AddFunctionBytecode(ctx, top_level_function, all_functions, use_size,
                        total_size);
  }
  if (!ctx->debugger_info) return all_functions;

  for (uint32_t i = 0, size = *use_size; i < size; ++i) {
    auto *b = all_functions[i];
    list_add_tail(&b->link, &ctx->debugger_info->bytecode_list);
    b->func_level_state = DEBUGGER_LOW_LEVEL_FUNCTION;
  }
  return all_functions;
}

void SetFunctionDebugFileName(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                              const char *filename, int len) {
  assert(b->has_debug);
  if (b->debug.filename) {
    return;
  }
  if (filename) {
    b->debug.filename = LEPUS_NewAtom(ctx, filename);
  } else {
    b->debug.filename = JS_ATOM_NULL;
  }
}

void SetFunctionDebugLineNum(LEPUSFunctionBytecode *b, int line_number) {
  assert(b->has_debug);
  b->debug.line_num = line_number;
}

void SetFunctionDebugColumnNum(LEPUSFunctionBytecode *b,
                               int64_t column_number) {
  assert(b->has_debug);
  b->debug.column_num = column_number;
}

void SetFunctionDebugPC2LineBufLen(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                   uint8_t *buf, int buf_len) {
  assert(b->has_debug);
  if (buf) {
    LEPUS_HeapObjStore(ctx, &b->debug.pc2line_buf,
                       static_cast<uint8_t *>(
                           lepus_mallocz(ctx, buf_len, ALLOC_TAG_WITHOUT_PTR)));
    if (!b->debug.pc2line_buf) {
      b->debug.pc2line_len = 0;
      return;
    }
    memcpy(b->debug.pc2line_buf, buf, buf_len);
    b->debug.pc2line_len = buf_len;
  } else {
    b->debug.pc2line_buf = NULL;
    b->debug.pc2line_len = 0;
  }
  b->pc2line_compact = 0;
}

uint32_t GetFunctionDebugId(LEPUSFunctionBytecode *b) {
  return b->function_id - 1;
}

// Gives a function its own copy of source and drops the shared source that it
// no longer reads. Leaves the function as it was if the copy fails.
static bool SetOwnFunctionSource(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                 const char *source, int32_t source_len) {
  if (ctx->rt->gc_enable) {
    char *copy = js_strmalloc_gc(ctx, source, source_len);
    if (!copy) return false;
    // Clear the flag only once the field holds a heap object, so that the
    // collector never visits a pointer into the shared source.
    LEPUS_HeapObjStore(ctx, &b->debug.source, (void *)copy);
    b->source_in_shared = 0;
  } else {
    char *copy = js_strmalloc(source, source_len);
    if (!copy) return false;
    if (!b->source_in_shared) system_free(b->debug.source);
    b->debug.source = copy;
    b->source_in_shared = 0;
  }
  b->debug.source_len = source_len;
  // Caller names are the only other text read from the shared source.
  if (b->debug.shared_source && !b->debug.caller_size) {
    if (ctx->rt->gc_enable) {
      LEPUS_HeapObjStore(ctx, &b->debug.shared_source,
                         static_cast<void *>(nullptr));
    } else {
      js_shared_source_release(ctx->rt, b->debug.shared_source);
      b->debug.shared_source = nullptr;
    }
  }
  return true;
}

void SetFunctionDebugSource(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                            const char *source, int32_t source_len) {
  assert(b->has_debug);
  SetOwnFunctionSource(ctx, b, source, source_len);
}

void SetFunctionDebugSourceOffset(LEPUSFunctionBytecode *b,
                                  int32_t source_offset) {
  if (!b || !b->has_debug) return;
  b->debug.source_offset = source_offset;
}

void SetFunctionScript(LEPUSFunctionBytecode *b, LEPUSScriptSource *script) {
  b->script = script;
}

// varinfo outside: getters
uint32_t GetFunctionVarDefCount(LEPUSFunctionBytecode *b) {
  if (!b->vardefs) return 0;
  return b->arg_count + b->var_count;
}

const char *GetFunctionVarDefName(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                  uint32_t idx) {
  if (!b->vardefs || idx >= b->arg_count + b->var_count) return nullptr;
  return LEPUS_AtomToCString(ctx, b->vardefs[idx].var_name);
}

int32_t GetFunctionVarDefScopeLevel(LEPUSFunctionBytecode *b, uint32_t idx) {
  if (!b->vardefs || idx >= b->arg_count + b->var_count) return -1;
  return b->vardefs[idx].scope_level;
}

int32_t GetFunctionVarDefScopeNext(LEPUSFunctionBytecode *b, uint32_t idx) {
  if (!b->vardefs || idx >= b->arg_count + b->var_count) return -1;
  return b->vardefs[idx].scope_next;
}

uint8_t GetFunctionVarDefFlags(LEPUSFunctionBytecode *b, uint32_t idx) {
  if (!b->vardefs || idx >= b->arg_count + b->var_count) return 0;
  JSBytecodeVarDef *vd = &b->vardefs[idx];
  return (vd->var_kind & 0x0F) | ((vd->is_const & 1) << 4) |
         ((vd->is_lexical & 1) << 5) | ((vd->is_captured & 1) << 6);
}

void SetFunctionVarDefs(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                        const char **var_names, const int32_t *scope_levels,
                        const int32_t *scope_nexts, const uint8_t *flags,
                        uint32_t count) {
  if (b->vardefs) return;  // already has vardefs, no-op
  if (!var_names || count == 0 || count != b->arg_count + b->var_count) return;

  JSBytecodeVarDef *vardefs = static_cast<JSBytecodeVarDef *>(lepus_mallocz(
      ctx, count * sizeof(JSBytecodeVarDef), ALLOC_TAG_WITHOUT_PTR));
  if (!vardefs) return;

  for (uint32_t i = 0; i < count; i++) {
    vardefs[i].var_name =
        var_names[i] ? LEPUS_NewAtom(ctx, var_names[i]) : JS_ATOM_NULL;
    int32_t scope_level = scope_levels ? scope_levels[i] : 0;
    int32_t scope_next = scope_nexts ? scope_nexts[i] : -1;
    if (scope_level < 0 || scope_level > 0xffffff) {
      for (uint32_t j = 0; j <= i; ++j)
        LEPUS_FreeAtom(ctx, vardefs[j].var_name);
      lepus_free(ctx, vardefs);
      return;
    }
    vardefs[i].scope_level = static_cast<uint32_t>(scope_level);
    vardefs[i].scope_next = scope_next;
    if (flags) {
      vardefs[i].var_kind = flags[i] & 0x0F;
      vardefs[i].is_const = (flags[i] >> 4) & 1;
      vardefs[i].is_lexical = (flags[i] >> 5) & 1;
      vardefs[i].is_captured = (flags[i] >> 6) & 1;
    }
  }
  LEPUS_HeapObjStore(ctx, &b->vardefs, (void *)vardefs);
  b->vardefs_ext = 1;
}

int64_t *GetFunctionLineNums(LEPUSContext *ctx, const LEPUSFunctionBytecode *b,
                             size_t *size) {
#ifdef ENABLE_QUICKJS_DEBUGGER
  if (!b->has_debug || !b->debug.pc2line_buf) return nullptr;
  const uint8_t *p = b->debug.pc2line_buf, *p_end = p + b->debug.pc2line_len;
  int64_t line_num = b->debug.line_num;
  uint32_t i = 0, pc = 0;
  int64_t *result = static_cast<int64_t *>(lepus_malloc(
      ctx, sizeof(int64_t) * b->byte_code_len, ALLOC_TAG_WITHOUT_PTR));
  if (!result) goto fail;
  while (p < p_end) {
    uint64_t dpc;
    int64_t diff;
    if (js_pc2line_next(b->pc2line_compact, &p, p_end, line_num, &dpc, &diff))
      goto fail;
    pc += dpc;
    while (i < pc && i < static_cast<uint32_t>(b->byte_code_len)) {
      result[i++] = line_num;
    }
    line_num += diff;
  }

  while (i < b->byte_code_len) {
    result[i++] = line_num;
  }

  *size = i;
  return result;
fail:
  if (!ctx->rt->gc_enable) {
    lepus_free(ctx, result);
  }
#endif
  *size = 0;
  return nullptr;
}

int32_t GetFunctionDebugSourceLen(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    return b->debug.source_len;
  } else {
    return -1;
  }
}

int32_t GetFunctionDebugSourceOffset(LEPUSContext *ctx,
                                     LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    return b->debug.source_offset;
  } else {
    return -1;
  }
}

// pause the vm
QJS_HIDE void RunMessageLoopOnPause(LEPUSContext *ctx) {
  auto pause_callback = ctx->rt->debugger_callbacks_.run_message_loop_on_pause;
  if (pause_callback) {
    pause_callback(ctx);
  }
}

// quit pause
QJS_HIDE void QuitMessageLoopOnPause(LEPUSContext *ctx) {
  auto quit_pause_callback =
      ctx->rt->debugger_callbacks_.quit_message_loop_on_pause;
  if (quit_pause_callback) {
    quit_pause_callback(ctx);
  }
}

/**
 * @brief get script by index
 */
QJS_HIDE LEPUSScriptSource *GetScriptByIndex(LEPUSContext *ctx,
                                             int32_t script_index) {
  struct list_head *el;
  int32_t idx = 0;
  list_for_each(el, &ctx->debugger_info->script_list) {
    LEPUSScriptSource *script = list_entry(el, LEPUSScriptSource, link);
    if (idx == script_index) {
      return script;
    } else {
      idx++;
    }
  }
  return NULL;
}

// add lepus.js script info into rt->script_list
LEPUSScriptSource *AddDebuggerScript(LEPUSContext *ctx, char *script_source,
                                     char *filename, int32_t source_len,
                                     int32_t end_line_num) {
  LEPUSScriptSource *script = static_cast<LEPUSScriptSource *>(lepus_mallocz(
      ctx, sizeof(LEPUSScriptSource), ALLOC_TAG_LEPUSScriptSource));
  HandleScope func_scope{ctx, script, HANDLE_TYPE_DIR_HEAP_OBJ};
  if (script) {
    script->id = ++(ctx->rt->next_script_id);
    script->is_debug_file = true;
    script->end_line = end_line_num;
    script->length = source_len;
    LEPUS_HeapObjStore(ctx, &script->url,
                       static_cast<char *>(
                           lepus_strdup(ctx, filename, ALLOC_TAG_WITHOUT_PTR)));
    LEPUS_HeapObjStore(
        ctx, &script->source,
        static_cast<char *>(lepus_malloc(
            ctx, static_cast<size_t>(source_len) + 1, ALLOC_TAG_WITHOUT_PTR)));
    if (script->source) {
      if (source_len > 0 && script_source) {
        memcpy(script->source, script_source, static_cast<size_t>(source_len));
      }
      script->source[source_len > 0 ? source_len : 0] = '\0';
    }
    script->source_map_url = NULL;
    ctx->debugger_info->script_num++;
    list_add_tail(&script->link, &ctx->debugger_info->script_list);
    LEPUS_WriteBarrierNoStore(ctx, script);
    if (ctx->debugger_info->is_debugger_enabled) {
      SendScriptParsedNotification(ctx, script);
    }
  }
  return script;
}

void InitDebuggerScript(LEPUSContext *ctx, LEPUSScriptSource *script) {
  AdjustBreakpoints(ctx, script);
}

QJS_HIDE const char *GetScriptSourceByScriptId(LEPUSContext *ctx,
                                               int32_t script_id) {
  struct list_head *el;
  list_for_each(el, &ctx->debugger_info->script_list) {
    LEPUSScriptSource *script = list_entry(el, LEPUSScriptSource, link);
    if (script->id == script_id) {
      return script->source;
    }
  }
  return "";
}

QJS_STATIC void GetFunctionScriptId(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                    int32_t &script_id, bool &is_lepus) {
  script_id = -1;
  if (!b->script) {
    auto *el = (ctx->debugger_info->script_list).next;
    if (el) {
      auto *script = list_entry(el, LEPUSScriptSource, link);
      if (script && script->url && (strcmp(script->url, "lepus.js") == 0)) {
        script_id = script->id;
        is_lepus = true;
      }
    }
  } else {
    script_id = b->script->is_debug_file ? b->script->id : -1;
    is_lepus = false;
  }
}

QJS_HIDE void GetCurrentLocation(LEPUSContext *ctx,
                                 struct LEPUSStackFrame *frame,
                                 const uint8_t *cur_pc, int32_t &line,
                                 int64_t &column, int32_t &script_id) {
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(frame->cur_func);
  if (p && lepus_class_has_bytecode(p->class_id)) {
    struct LEPUSFunctionBytecode *b = p->u.func.function_bytecode;
    if (!b || !b->has_debug) return;

    bool is_lepus = false;
    GetFunctionScriptId(ctx, b, script_id, is_lepus);

    const uint8_t *pc = frame != ctx->rt->current_stack_frame || !cur_pc
                            ? frame->cur_pc
                            : cur_pc;

    int64_t line_num1 =
        find_line_num(ctx, b, (uint32_t)(pc - b->byte_code_buf - 1));
    ComputeLineCol(line_num1, &line, &column);
  }
}

QJS_HIDE int32_t GetScriptIdByFunctionBytecode(
    LEPUSContext *ctx, struct LEPUSFunctionBytecode *b) {
  struct list_head *el, *el1;
  struct LEPUSFunctionBytecode *bytecode;
  list_for_each_safe(el, el1, &ctx->debugger_info->bytecode_list) {
    bytecode = list_entry(el, LEPUSFunctionBytecode, link);
    if (bytecode == b && bytecode->script) {
      return bytecode->script->id;
    }
  }
  return -1;
}

QJS_HIDE LEPUSFunctionBytecode *GetFunctionBytecodeByScriptId(
    LEPUSContext *ctx, int32_t script_id) {
  struct list_head *el, *el1;
  list_for_each_safe(el, el1, &ctx->debugger_info->bytecode_list) {
    LEPUSFunctionBytecode *b = list_entry(el, LEPUSFunctionBytecode, link);
    // return top level bytecode
    if (b->script && b->func_level_state == DEBUGGER_TOP_LEVEL_FUNCTION &&
        b->script->id == script_id) {
      return b;
    }
  }
  return NULL;
}

void DebuggerSetPropertyStr(LEPUSContext *ctx, LEPUSValueConst this_obj,
                            const char *prop, LEPUSValue val) {
  JSAtom atom;
  atom = LEPUS_NewAtom(ctx, prop);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(this_obj);
#ifdef ENABLE_COMPATIBLE_MM
  if (ctx->gc_enable) {
    HandleScope func_scope{ctx->rt};
    func_scope.PushLEPUSAtom(atom);
    JSPropertyGC *gc_pr = add_property_gc(ctx, p, atom, LEPUS_PROP_C_W_E);
    if (likely(gc_pr)) LEPUS_HeapObjStore(ctx, &gc_pr->u.value, val);
    return;
  }
#endif
  JSProperty *pr = add_property(ctx, p, atom, LEPUS_PROP_C_W_E);
  if (likely(pr)) {
    pr->u.value = val;
  } else {
    LEPUS_FreeValue(ctx, val);
  }
  LEPUS_FreeAtom(ctx, atom);
  return;
}

LEPUSObject *DebuggerCreateObjFromShape(LEPUSDebuggerInfo *info, LEPUSValue obj,
                                        int32_t argc, LEPUSValue *argv) {
  JSShape *result_sh = LEPUS_VALUE_GET_OBJ(obj)->shape;
  auto *ctx = info->ctx;
  auto result = DEBUGGER_COMPATIBLE_CALL_RET(ctx, JS_NewObjectFromShape, ctx,
                                             js_dup_shape(result_sh), 1);
  auto *p = LEPUS_VALUE_GET_OBJ(result);
  if (!p) {
    if (!ctx->gc_enable) {
      for (uint32_t i = 0; i < argc; ++i) {
        LEPUS_FreeValue(ctx, argv[i]);
      }
    }
    return nullptr;
  }
  assert(argc <= p->shape->prop_count);
  for (uint32_t i = 0, size = p->shape->prop_count; i < size; ++i) {
    if (ctx->gc_enable) {
      LEPUS_HeapObjStore(ctx, &p->gc_prop[i].u.value, argv[i]);
    } else {
      p->prop[i].u.value = argv[i];
    }
  }
  return p;
}

LEPUSValue DebuggerDupException(LEPUSContext *ctx) {
  LEPUSValue val = ctx->rt->current_exception;
  LEPUS_DupValue(ctx, val);
  return val;
}

QJS_HIDE void SetDebuggerStepStatement(LEPUSDebuggerInfo *info,
                                       LEPUSContext *ctx,
                                       const uint8_t *cur_pc) {
  if (!info) return;
  LEPUSValue val = LEPUS_UNDEFINED;
  LEPUSValue function = ctx->rt->current_stack_frame->cur_func;
  struct LEPUSFunctionBytecode *b = JS_GetFunctionBytecode(function);
  int op_code = *(cur_pc - 1);
  switch ((op_code)) {
    case OP_push_const:
      val = b->cpool[get_u32(cur_pc)];
      break;
    case OP_push_const8:
      val = b->cpool[*cur_pc];
      break;
    default:
      break;
  }
  const char *name = LEPUS_ToCStringLen2(ctx, NULL, val, 0);
  if (name && strcmp(name, "statement") == 0) {
    // statement here
    info->step_statement = true;
  }
  if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, name);
  return;
}

QJS_HIDE void DebuggerSetFunctionBytecodeScript(LEPUSContext *ctx,
                                                JSFunctionDef *fd,
                                                LEPUSFunctionBytecode *b) {
  b->func_level_state = DEBUGGER_LOW_LEVEL_FUNCTION;
  b->script = fd->script;
  if (b->script != NULL) {
    b->func_level_state = DEBUGGER_TOP_LEVEL_FUNCTION;
  } else if (fd->parent != NULL) {
    // set function bytecode script: top level function script
    JSFunctionDef *p = fd->parent;
    while (p->script == NULL && p->parent != NULL) {
      p = p->parent;
    }
    b->script = p->script;
  }
  // add bytecode to bytecode_list
  list_add_tail(&b->link, &ctx->debugger_info->bytecode_list);
}

QJS_STATIC void SetScriptSourceMappingUrl(LEPUSContext *ctx,
                                          LEPUSScriptSource *script) {
  if (!script->source) return;
  char *source_map_url = FindDebuggerMagicContent(
      ctx, script->source, (char *)"sourceMappingURL", 0);
  if (source_map_url) {
    LEPUS_HeapObjStore(ctx, &script->source_map_url, source_map_url);
  }
  return;
}

QJS_HIDE char *DebuggerSetScriptHash(LEPUSContext *ctx, const char *src,
                                     int32_t id) {
  const int32_t buf_len = 64;
  char *buf = static_cast<char *>(
      lepus_malloc(ctx, (sizeof(char) * buf_len), ALLOC_TAG_WITHOUT_PTR));
  if (buf) {
    uint64_t h = 0;
    while (*src) {
      h = h * 31 + *src++;
    }
    h = h * 31 + id;
    snprintf(buf, buf_len, "%llu", (unsigned long long)h);
  }
  return buf;
}

QJS_STATIC void SetScriptUrl(LEPUSContext *ctx, const char *filename,
                             LEPUSScriptSource *script) {
  script->url = NULL;
  if (*filename) {
    LEPUS_HeapObjStore(ctx, &script->url,
                       static_cast<char *>(
                           lepus_strdup(ctx, filename, ALLOC_TAG_WITHOUT_PTR)));
  } else if (script->source) {
    char *source_url = FindDebuggerMagicContent(ctx, (char *)script->source,
                                                (char *)"sourceURL", 0);
    if (source_url) {
      script->url = lepus_strdup(ctx, source_url, ALLOC_TAG_WITHOUT_PTR);
      if (!ctx->gc_enable) {
        lepus_free(ctx, source_url);
      }
    } else {
      script->url = lepus_strdup(ctx, "", ALLOC_TAG_WITHOUT_PTR);
    }
    LEPUS_WriteBarrierNoStore(ctx, script->url);
  }
  return;
}

QJS_STATIC void SetScriptHash(LEPUSContext *ctx, LEPUSScriptSource *script) {
  script->hash = NULL;
  if (script->source) {
    char *hash = DebuggerSetScriptHash(ctx, script->source, script->id);
    LEPUS_HeapObjStore(ctx, &script->hash, hash);
  }
}

QJS_STATIC void SendParseScriptNotification(LEPUSContext *ctx,
                                            LEPUSScriptSource *script,
                                            int32_t err, int32_t view_id) {
  if (ctx->debugger_info->is_debugger_enabled) {
    if (!err) {
      if (view_id == -1) {
        SendScriptParsedNotification(ctx, script);
      } else {
        SendScriptParsedNotificationWithViewID(ctx, script, view_id);
      }
    } else {
      if (view_id == -1) {
        SendScriptFailToParseNotification(ctx, script);
      } else {
        SendScriptFailToParseNotificationWithViewID(ctx, script, view_id);
      }
    }
  }
}

QJS_STATIC bool IsDebuggerFile(const char *filename) {
  return filename && strcmp(filename, "quickjsTriggerTimer.js") != 0;
}

// get view id from filename
// filename format: file://viewx/app-service.js
QJS_STATIC int32_t GetViewID(const char *filename) {
  int32_t view_id = -1;
  const char *file_head = "file://view";
  size_t file_head_len = strlen(file_head);
  size_t file_name_len = strlen(filename);
  if (filename && strncmp(filename, file_head, file_head_len) == 0) {
    view_id = 0;
    for (size_t i = file_head_len; i < file_name_len && filename[i] != '/';
         i++) {
      if (filename[i] >= '0' && filename[i] <= '9') {
        view_id = view_id * 10 + (filename[i] - '0');
      }
    }
  }
  return view_id;
}

int32_t GetExecutionContextId(LEPUSContext *ctx) {
  struct list_head *el, *el1;
  LEPUSRuntime *rt = ctx->rt;
  int32_t index = 0;
  list_for_each_safe(el, el1, &rt->context_list) {
    LEPUSContext *ctx1 = list_entry(el, LEPUSContext, link);
    if (ctx1 == ctx) {
      return index;
    } else {
      index++;
    }
  }
  // not found
  return -1;
}

QJS_HIDE void DebuggerParseScript(LEPUSContext *ctx, const char *input,
                                  size_t input_len, JSFunctionDef *fd,
                                  const char *filename, int32_t end_line_num,
                                  int32_t err, int start_line_number) {
  auto *debug_info = ctx->debugger_info;
  if (!debug_info) return;
  LEPUSScriptSource *script = NULL;
  HandleScope func_scope{ctx};

  if (IsDebuggerFile(filename)) {
    script = static_cast<LEPUSScriptSource *>(lepus_mallocz(
        ctx, sizeof(LEPUSScriptSource), ALLOC_TAG_LEPUSScriptSource));
    func_scope.PushHandle(script, HANDLE_TYPE_DIR_HEAP_OBJ);
    if (script) {
      script->id = ++ctx->rt->next_script_id;
      script->is_debug_file = (strcmp(filename, "<input>") != 0);
      script->length = input_len;
      LEPUS_HeapObjStore(ctx, &script->source,
                         static_cast<char *>(lepus_malloc(
                             ctx, input_len + 1, ALLOC_TAG_WITHOUT_PTR)));
      if (script->source) {
        if (input_len > 0 && input) {
          memcpy(script->source, input, input_len);
        }
        script->source[input_len] = '\0';
      }
      script->end_line = end_line_num + start_line_number;
      SetScriptUrl(ctx, filename, script);
      SetScriptSourceMappingUrl(ctx, script);
      SetScriptHash(ctx, script);
      debug_info->script_num++;
      list_add_tail(&script->link, &ctx->debugger_info->script_list);
      LEPUS_WriteBarrierNoStore(ctx, script);
    }
  }

  if (script) {
    fd->source_len = input_len;
    fd->source_offset = 0;
    if (script->source) {
      if (ctx->gc_enable || err) {
        // fd->source free in js_free_function_def
        LEPUS_HeapObjStore(ctx, &fd->source,
                           js_strmalloc_gc(ctx, script->source, input_len));
      } else {
        fd->source = script->source;
      }
    } else {
      fd->source = nullptr;
    }
    LEPUS_HeapObjStore(ctx, &fd->script, script);
    int32_t view_id = GetViewID(filename);
    const char *script_url = script ? script->url : nullptr;
    if (!(script_url && strcmp(script_url, "<input>") == 0)) {
      SendParseScriptNotification(ctx, script, err, view_id);
    }
  }
  return;
}

void DebuggerPause(LEPUSContext *ctx, LEPUSValue val, const uint8_t *pc) {
  auto *info = ctx->debugger_info;
  if (!info) return;
  const char *name = LEPUS_ToCStringLen2(ctx, NULL, val, 0);
  HandleScope func_scope{ctx, &name, HANDLE_TYPE_CSTRING};
  // only pause when breakpoint is active
  if (info->breakpoints_is_active && name && strcmp(name, "debugger") == 0) {
    PauseOnDebuggerKeyword(info, pc);
  }
  if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, name);
  return;
}

const char *GetFunctionDebugSource(LEPUSContext *ctx,
                                   LEPUSFunctionBytecode *b) {
  if (!b || !b->has_debug) return NULL;
  // Callers read a NUL-terminated string, so give the function a copy of its
  // own text.
  if (b->source_in_shared &&
      !SetOwnFunctionSource(ctx, b, b->debug.source, b->debug.source_len))
    return NULL;
  return b->debug.source;
}

// Callers decode the table themselves, so they get the legacy encoding.
uint8_t *GetFunctionDebugPC2LineBuf(LEPUSContext *ctx,
                                    LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    if (js_pc2line_set_encoding(ctx, b, FALSE)) return NULL;
    return b->debug.pc2line_buf;
  }
  return NULL;
}

int GetFunctionDebugPC2LineLen(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    if (js_pc2line_set_encoding(ctx, b, FALSE)) return 0;
    return b->debug.pc2line_len;
  }
  return 0;
}

uint32_t DebuggerGetFuncSize(LEPUSContext *ctx) {
  return ctx->next_function_id - 1;  // next_function_id start from 1
}

const char *GetFunctionDebugFileName(LEPUSContext *ctx,
                                     LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    return LEPUS_AtomToCString(ctx, b->debug.filename);
  }
  return NULL;
}

const char *GetFunctionName(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  if (b) {
    if (b->func_name == JS_ATOM_NULL) return NULL;
    return LEPUS_AtomToCString(ctx, b->func_name);
  }
  return NULL;
}

int32_t GetFunctionDebugLineNum(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    return b->debug.line_num - 1;
  } else {
    return -1;
  }
}

void SetDebuggerEndLineNum(LEPUSContext *ctx, int32_t end_line_num) {
  if (ctx->debugger_info) {
    ctx->debugger_info->end_line_num = end_line_num;
  }
}

int GetFunctionBytecodeLen(LEPUSFunctionBytecode *b) {
  if (b) {
    return b->byte_code_len;
  } else {
    return -1;
  }
}

int64_t GetFunctionDebugColumnNum(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  if (b && b->has_debug) {
    return b->debug.column_num;
  }
  return -1;
}

PCScope::PCScope(LEPUSContext *ctx) : ctx_(ctx) {
  pc_ = ctx_->debugger_info->debugger_current_pc;
}

PCScope::~PCScope() { ctx_->debugger_info->debugger_current_pc = pc_; }

// send Debugger.paused event, do not call run_message_loop_on_pause
static void SendPausedEventWithoutPause(
    LEPUSContext *ctx, LEPUSDebuggerInfo *info, const uint8_t *cur_pc,
    LEPUSValue breakpoint_id, const char *reason, int32_t view_id = -1) {
  LEPUSValue paused_params = LEPUS_NewObject(ctx);
  if (LEPUS_IsException(paused_params)) {
    return;
  }
  HandleScope func_scope(ctx, &paused_params, HANDLE_TYPE_LEPUS_VALUE);
  // get call stack the virtual machine stopped on
  LEPUSValue callFrames = BuildBacktrace(ctx, cur_pc);
  if (!LEPUS_IsUndefined(callFrames)) {
    func_scope.PushHandle(&callFrames, HANDLE_TYPE_LEPUS_VALUE);
    DebuggerSetPropertyStr(ctx, paused_params, "callFrames", callFrames);
  }
  LEPUSValue param_reason = LEPUS_NewString(ctx, reason);
  if (!LEPUS_IsException(param_reason)) {
    func_scope.PushHandle(&param_reason, HANDLE_TYPE_LEPUS_VALUE);
    DebuggerSetPropertyStr(ctx, paused_params, "reason", param_reason);
  }

  if (!LEPUS_IsUndefined(breakpoint_id)) {
    LEPUSValue param_hit_breakpoints = LEPUS_NewArray(ctx);
    func_scope.PushHandle(&param_hit_breakpoints, HANDLE_TYPE_LEPUS_VALUE);
    LEPUS_SetPropertyUint32(ctx, param_hit_breakpoints, 0,
                            LEPUS_DupValue(ctx, breakpoint_id));
    DebuggerSetPropertyStr(ctx, paused_params, "hitBreakpoints",
                           param_hit_breakpoints);
  }

  // remove breakpoint which specific location flag is true
  if (info->special_breakpoints) {
    int32_t bp_num = info->breakpoints_num;
    for (int32_t i = 0; i < bp_num; i++) {
      LEPUSBreakpoint *bp = info->bps + i;
      if (bp->specific_location) {
        // remove
        DeleteBreakpoint(info, i);
        break;
      }
    }
    info->special_breakpoints = 0;
  }

  // set "data" property if break by exception
  if (reason && strcmp(reason, "exception") == 0) {
    LEPUSValue exception = DebuggerDupException(ctx);
    LEPUSValue remote_object =
        GetRemoteObject(ctx, exception, 0, 0);  // free exception
    func_scope.PushHandle(&remote_object, HANDLE_TYPE_LEPUS_VALUE);
    DebuggerSetPropertyStr(ctx, paused_params, "data", remote_object);
  }
  // send "Debugger.paused" event
  SendNotification(ctx, "Debugger.paused", paused_params, view_id);
}

// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#event-paused
// send Debugger.paused event, and call run_message_loop_on_pause
void SendPausedEvent(LEPUSDebuggerInfo *info, const uint8_t *cur_pc,
                     LEPUSValue breakpoint_id, const char *reason) {
  LEPUSContext *ctx = info->ctx;
  // if already in pause state, do not need to generate PauseStateScope
  PauseStateScope ps(info);
  {
    SendPausedEventWithoutPause(ctx, info, cur_pc, breakpoint_id, reason);
    RunMessageLoopOnPause(ctx);
  }
}

void HandleDebuggerException(LEPUSContext *ctx) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (!info) return;
  // if no need to pause at exception, return
  if (!info->exception_breakpoint) return;
  const uint8_t *pc = ctx->debugger_info->debugger_current_pc;
  SendPausedEvent(info, pc, LEPUS_UNDEFINED, "exception");
  ProcessProtocolMessages(info);
}

static void FreeFixedShapeObj(LEPUSDebuggerInfo *info) {
  auto *ctx = info->ctx;
  auto &fixed_shape_obj = info->debugger_obj;
  LEPUS_FreeValue(ctx, fixed_shape_obj.response);
  LEPUS_FreeValue(ctx, fixed_shape_obj.notification);
  LEPUS_FreeValue(ctx, fixed_shape_obj.breakpoint);
  LEPUS_FreeValue(ctx, fixed_shape_obj.bp_location);
  LEPUS_FreeValue(ctx, fixed_shape_obj.result);
  LEPUS_FreeValue(ctx, fixed_shape_obj.preview_prop);
}

static void FreeStringPool(LEPUSDebuggerInfo *info) {
  auto *ctx = info->ctx;
  auto &literal_pool = info->literal_pool;
#define DebuggerFreeStringPool(name, str) \
  LEPUS_FreeValue(ctx, literal_pool.name);
  QJSDebuggerStringPool(DebuggerFreeStringPool)
#undef DebuggerFreeStringPool
}

static void InitializeShape(LEPUSContext *ctx, LEPUSObject *p,
                            const char *key) {
  JSAtom atom = LEPUS_NewAtom(ctx, key);
#ifdef ENABLE_COMPATIBLE_MM
  if (ctx->gc_enable) {
    HandleScope func_scope(ctx);
    func_scope.PushLEPUSAtom(atom);
    JSPropertyGC *gc_pr = add_property_gc(ctx, p, atom, LEPUS_PROP_C_W_E);
    if (gc_pr) {
      gc_pr->u.value = LEPUS_UNDEFINED;
    }
    return;
  }
#endif

  JSProperty *pr = add_property(ctx, p, atom, LEPUS_PROP_C_W_E);
  LEPUS_FreeAtom(ctx, atom);
  if (pr) pr->u.value = LEPUS_UNDEFINED;
  return;
}

static void InitFixedShapeResult(LEPUSDebuggerInfo *info) {
  LEPUSContext *ctx = info->ctx;
  LEPUSValue obj = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_HeapObjStore(ctx, &info->debugger_obj.result, obj);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(info->debugger_obj.result);
  InitializeShape(ctx, p, "result");
}

static void InitFixedShapePreviewProp(LEPUSDebuggerInfo *info) {
  LEPUSContext *ctx = info->ctx;
  LEPUSValue obj = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_HeapObjStore(ctx, &info->debugger_obj.preview_prop, obj);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(info->debugger_obj.preview_prop);
  InitializeShape(ctx, p, "name");
  InitializeShape(ctx, p, "type");
  InitializeShape(ctx, p, "value");
}

static void InitFixedShapeBPLocation(LEPUSDebuggerInfo *info) {
  LEPUSContext *ctx = info->ctx;
  LEPUSValue obj = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_HeapObjStore(ctx, &info->debugger_obj.bp_location, obj);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(info->debugger_obj.bp_location);
  InitializeShape(ctx, p, "scriptId");
  InitializeShape(ctx, p, "lineNumber");
  InitializeShape(ctx, p, "columnNumber");
}

static void InitFixedShapeBreakpoint(LEPUSDebuggerInfo *info) {
  LEPUSContext *ctx = info->ctx;
  LEPUSValue obj = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_HeapObjStore(ctx, &info->debugger_obj.breakpoint, obj);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(info->debugger_obj.breakpoint);
  InitializeShape(ctx, p, "breakpointId");
  InitializeShape(ctx, p, "locations");
}

static void InitFixedShapeNotification(LEPUSDebuggerInfo *info) {
  LEPUSContext *ctx = info->ctx;
  LEPUSValue obj = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_HeapObjStore(ctx, &info->debugger_obj.notification, obj);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(info->debugger_obj.notification);
  InitializeShape(ctx, p, "method");
  InitializeShape(ctx, p, "params");
}

static void InitFixedShapeResponse(LEPUSDebuggerInfo *info) {
  LEPUSContext *ctx = info->ctx;
  LEPUSValue obj = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_HeapObjStore(ctx, &info->debugger_obj.response, obj);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(info->debugger_obj.response);
  InitializeShape(ctx, p, "id");
  InitializeShape(ctx, p, "result");
}

static void InitializeFixedShapeObj(LEPUSDebuggerInfo *info) {
  InitFixedShapeResponse(info);
  InitFixedShapeNotification(info);
  InitFixedShapeBreakpoint(info);
  InitFixedShapeBPLocation(info);
  InitFixedShapeResult(info);
  InitFixedShapePreviewProp(info);
}

static void InitializeStringPool(LEPUSDebuggerInfo *info) {
  auto *ctx = info->ctx;
  auto &literal_pool = info->literal_pool;
#define DebuggerInitializeStringPool(name, str) \
  LEPUS_HeapObjStore(ctx, &literal_pool.name, LEPUS_NewString(ctx, str));
  QJSDebuggerStringPool(DebuggerInitializeStringPool)
#undef DebuggerInitializeStringPool
}

QJS_STATIC void OnConsoleMessageInspect(LEPUSContext *, LEPUSValue, uint32_t);

QJS_STATIC void CommonLog(LEPUSContext *ctx, LEPUSValueConst this_val, int argc,
                          LEPUSValueConst *argv, int magic) {
  auto *debugger_info = ctx->debugger_info;
  if (!debugger_info || LEPUS_IsNull(debugger_info->console.messages) ||
      debugger_info->eval_throw_on_side_effect)
    return;
  const char *tag_table[] = {"log",
                             "info",
                             "debug",
                             "error",
                             "warning",
                             "log",
                             "",
                             "",
                             "log",
                             "table",
                             "clear",
                             "startGroup",
                             "startGroupCollapsed",
                             "endGroup"};
  const char *tag = tag_table[magic];
  if (*tag == '\0') return;
  int real_param = 0;
  LEPUSValue console_msg = LEPUS_NewArray(ctx);
  HandleScope func_scope{ctx, &console_msg, HANDLE_TYPE_LEPUS_VALUE};
  if (argc == 0) {
    char console_name[256];
    switch (magic) {
      case JS_CONSOLE_TABLE:
        if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, console_msg);
        return;
      case JS_CONSOLE_CLEAR:
        snprintf(console_name, sizeof(console_name), "console.%s", "clear");
        break;
      case JS_CONSOLE_GROUP:
        snprintf(console_name, sizeof(console_name), "console.%s", "group");
        break;
      case JS_CONSOLE_GROUPCOLLAPSED:
        snprintf(console_name, sizeof(console_name), "console.%s",
                 "groupCollapsed");
        break;
      case JS_CONSOLE_GROUPEND:
        snprintf(console_name, sizeof(console_name), "console.%s", "groupEnd");
        break;
      default:
        break;
    }
    LEPUSValue name = LEPUS_NewString(ctx, console_name);
    HandleScope block_scope(ctx, &name, HANDLE_TYPE_LEPUS_VALUE);
    LEPUS_SetPropertyUint32(ctx, console_msg, real_param++,
                            LEPUS_DupValue(ctx, name));
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, name);
  }
  int argc_idx;
  for (argc_idx = 0; argc_idx < argc; argc_idx++) {
    LEPUS_SetPropertyUint32(ctx, console_msg, real_param++,
                            LEPUS_DupValue(ctx, argv[argc_idx]));
  }
  LEPUSValue str = LEPUS_NewString(ctx, tag);
  func_scope.PushHandle(&str, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_SetPropertyStr(ctx, console_msg, "tag", str);
  LEPUS_SetPropertyStr(ctx, console_msg, "timestamp",
                       LEPUS_NewInt64(ctx, date_now()));
  {
    // GetStackTrace
    LEPUSValue stack_trace = LEPUS_NewObject(ctx);
    HandleScope block_scope{ctx, &stack_trace, HANDLE_TYPE_LEPUS_VALUE};
    GetConsoleStackTrace(ctx, &stack_trace);
    LEPUS_SetPropertyStr(ctx, console_msg, "stackTrace", stack_trace);
    LEPUS_SetPropertyStr(ctx, console_msg, "url",
                         LEPUS_GetPropertyStr(ctx, stack_trace, "url"));
    JSAtom atom = LEPUS_NewAtom(ctx, "url");
    block_scope.PushLEPUSAtom(atom);
    LEPUS_DeleteProperty(ctx, stack_trace, atom, 0);
    if (!ctx->rt->gc_enable) LEPUS_FreeAtom(ctx, atom);
  }

  int32_t idx = 0;
  if (debugger_info->console.length < MAX_MESSAGE_COUNT) {
    idx = static_cast<int32_t>(GetConsoleMessageIndex(
        debugger_info->console, debugger_info->console.length));
    debugger_info->console.length++;
  } else {
    idx = debugger_info->console.head;
    InvalidateConsoleMessageSlot(debugger_info->console,
                                 static_cast<uint32_t>(idx));
    debugger_info->console.head =
        (debugger_info->console.head + 1) % MAX_MESSAGE_COUNT;
  }
  LEPUS_SetPropertyUint32(ctx, debugger_info->console.messages, idx,
                          LEPUS_DupValue(ctx, console_msg));

  LEPUSRuntime *rt = ctx->rt;
  if (ctx->debugger_info->is_runtime_enabled) {
    // Bind remote-object serialization in this notification to the current
    // console ring-buffer slot, so objectId generation stays inside the
    // console message lifetime domain instead of escaping to running_state.
    ScopedConsoleMessageSlot console_scope(ctx, static_cast<uint32_t>(idx));
    SendConsoleAPICalledNotification(ctx, &console_msg);
  }
  auto console_message_cb = rt->debugger_callbacks_.console_message;
  if (console_message_cb) {
    console_message_cb(ctx, magic, argv, argc);
  }

  if (ctx->console_inspect) {
    OnConsoleMessageInspect(ctx, console_msg, static_cast<uint32_t>(idx));
  }
  if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, console_msg);
  return;
}

QJS_STATIC LEPUSValue DebuggerLog(LEPUSContext *ctx, LEPUSValueConst this_val,
                                  int argc, LEPUSValueConst *argv, int magic) {
  CommonLog(ctx, this_val, argc, argv, magic);
  return LEPUS_UNDEFINED;
}

QJS_STATIC LEPUSValue ConsoleCount(LEPUSContext *ctx, LEPUSValueConst this_val,
                                   int argc, LEPUSValueConst *argv) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (info) {
    HandleScope func_scope(ctx);
    const char *label = "default";
    if (argc > 0) {
      const char *cstr = LEPUS_ToCString(ctx, argv[0]);
      if (cstr) {
        label = cstr;
        func_scope.PushHandle(&label, HANDLE_TYPE_CSTRING);
      }
    }

    info->count_map[label]++;

    char output[256];
    snprintf(output, sizeof(output), "%s: %d", label, info->count_map[label]);
    LEPUSValue outputValue = LEPUS_NewString(ctx, output);
    func_scope.PushHandle(&outputValue, HANDLE_TYPE_LEPUS_VALUE);
    CommonLog(ctx, this_val, 1, &outputValue, JS_CONSOLE_LOG);

    if (strcmp(label, "default") != 0 && !ctx->rt->gc_enable) {
      LEPUS_FreeCString(ctx, const_cast<char *>(label));
    }
    if (!ctx->rt->gc_enable) {
      LEPUS_FreeValue(ctx, outputValue);
    }
  }
  return LEPUS_UNDEFINED;
}

QJS_STATIC LEPUSValue ConsoleCountReset(LEPUSContext *ctx,
                                        LEPUSValueConst this_val, int argc,
                                        LEPUSValueConst *argv) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (info) {
    HandleScope func_scope(ctx);
    const char *label = "default";
    if (argc > 0) {
      const char *cstr = LEPUS_ToCString(ctx, argv[0]);
      if (cstr) {
        label = cstr;
        func_scope.PushHandle(&label, HANDLE_TYPE_CSTRING);
      }
    }

    if (info->count_map.find(label) == info->count_map.end()) {
      char warningMsg[256];
      snprintf(warningMsg, sizeof(warningMsg), "Count for '%s' does not exist",
               label);
      LEPUSValue warningValue = LEPUS_NewString(ctx, warningMsg);
      HandleScope block_scope{ctx, &warningValue, HANDLE_TYPE_LEPUS_VALUE};
      CommonLog(ctx, this_val, 1, &warningValue, JS_CONSOLE_WARN);
      if (strcmp(label, "default") != 0 && !ctx->rt->gc_enable) {
        LEPUS_FreeCString(ctx, const_cast<char *>(label));
      }
      if (!ctx->rt->gc_enable) {
        LEPUS_FreeValue(ctx, warningValue);
      }
      return LEPUS_UNDEFINED;
    }
    info->count_map.erase(label);
    if (strcmp(label, "default") != 0 && !ctx->rt->gc_enable) {
      LEPUS_FreeCString(ctx, const_cast<char *>(label));
    }
  }
  return LEPUS_UNDEFINED;
}

QJS_STATIC LEPUSValue ConsoleTime(LEPUSContext *ctx, LEPUSValueConst this_val,
                                  int argc, LEPUSValueConst *argv) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (info) {
    HandleScope func_scope(ctx);
    const char *timerName = "default";
    if (argc > 0) {
      const char *cstr = LEPUS_ToCString(ctx, argv[0]);
      if (cstr) {
        timerName = cstr;
        func_scope.PushHandle(&timerName, HANDLE_TYPE_CSTRING);
      }
    }

    if (info->timers.find(timerName) != info->timers.end()) {
      char warningMsg[256];
      snprintf(warningMsg, sizeof(warningMsg), "Timer '%s' already exists",
               timerName);
      LEPUSValue warningValue = LEPUS_NewString(ctx, warningMsg);
      HandleScope block_scope{ctx, &warningValue, HANDLE_TYPE_LEPUS_VALUE};
      CommonLog(ctx, this_val, 1, &warningValue, JS_CONSOLE_WARN);
      if (strcmp(timerName, "default") != 0 && !ctx->rt->gc_enable) {
        LEPUS_FreeCString(ctx, const_cast<char *>(timerName));
      }
      if (!ctx->rt->gc_enable) {
        LEPUS_FreeValue(ctx, warningValue);
      }
      return LEPUS_UNDEFINED;
    }

    info->timers[timerName] = std::chrono::high_resolution_clock::now();
    if (strcmp(timerName, "default") != 0 && !ctx->rt->gc_enable) {
      LEPUS_FreeCString(ctx, const_cast<char *>(timerName));
    }
  }
  return LEPUS_UNDEFINED;
}

QJS_STATIC LEPUSValue ConsoleTimeLog(LEPUSContext *ctx,
                                     LEPUSValueConst this_val, int argc,
                                     LEPUSValueConst *argv) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (info) {
    HandleScope func_scope(ctx);
    const char *timerName = "default";
    if (argc > 0) {
      const char *cstr = LEPUS_ToCString(ctx, argv[0]);
      if (cstr) {
        timerName = cstr;
        func_scope.PushHandle(&timerName, HANDLE_TYPE_CSTRING);
      }
    }

    auto it = info->timers.find(timerName);
    if (it == info->timers.end()) {
      char warningMsg[256];
      snprintf(warningMsg, sizeof(warningMsg), "Timer '%s' does not exist",
               timerName);
      LEPUSValue warningValue = LEPUS_NewString(ctx, warningMsg);
      HandleScope block_scope{ctx, &warningValue, HANDLE_TYPE_LEPUS_VALUE};
      CommonLog(ctx, this_val, 1, &warningValue, JS_CONSOLE_WARN);
      if (strcmp(timerName, "default") != 0 && !ctx->rt->gc_enable) {
        LEPUS_FreeCString(ctx, const_cast<char *>(timerName));
      }
      if (!ctx->rt->gc_enable) {
        LEPUS_FreeValue(ctx, warningValue);
      }
      return LEPUS_UNDEFINED;
    }

    auto now = std::chrono::high_resolution_clock::now();
    auto duration =
        std::chrono::duration<double>(now - it->second).count() * 1000;

    char output[256];
    snprintf(output, sizeof(output), "%s: %.10f ms", timerName, duration);
    LEPUSValue outputValue = LEPUS_NewString(ctx, output);
    func_scope.PushHandle(&outputValue, HANDLE_TYPE_LEPUS_VALUE);
    CommonLog(ctx, this_val, 1, &outputValue, JS_CONSOLE_LOG);

    if (strcmp(timerName, "default") != 0 && !ctx->rt->gc_enable) {
      LEPUS_FreeCString(ctx, const_cast<char *>(timerName));
    }
    if (!ctx->rt->gc_enable) {
      LEPUS_FreeValue(ctx, outputValue);
    }
  }
  return LEPUS_UNDEFINED;
}

QJS_STATIC LEPUSValue ConsoleTimeEnd(LEPUSContext *ctx,
                                     LEPUSValueConst this_val, int argc,
                                     LEPUSValueConst *argv) {
  ConsoleTimeLog(ctx, this_val, argc, argv);
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (info) {
    HandleScope func_scope(ctx);
    const char *timerName = "default";
    if (argc > 0) {
      const char *cstr = LEPUS_ToCString(ctx, argv[0]);
      if (cstr) {
        timerName = cstr;
        func_scope.PushHandle(&timerName, HANDLE_TYPE_CSTRING);
      }
    }

    auto it = info->timers.find(timerName);
    if (it != info->timers.end()) {
      info->timers.erase(it);
    }
    if (strcmp(timerName, "default") != 0 && !ctx->rt->gc_enable) {
      LEPUS_FreeCString(ctx, const_cast<char *>(timerName));
    }
  }
  return LEPUS_UNDEFINED;
}

QJS_HIDE void JS_AddIntrinsicConsole(LEPUSContext *ctx) {
  LEPUSValue global = ctx->global_obj;
  LEPUSValue console = LEPUS_NewObject(ctx);
  HandleScope func_scope{ctx, &console, HANDLE_TYPE_LEPUS_VALUE};
  LEPUS_SetPropertyStr(ctx, global, "console", console);
  LEPUSValue cfunc = LEPUS_UNDEFINED;
  func_scope.PushHandle(&cfunc, HANDLE_TYPE_LEPUS_VALUE);
#define RegisterConsole(name, type)                                          \
  cfunc =                                                                    \
      LEPUS_NewCFunctionMagic(ctx, DebuggerLog, name, 1,                     \
                              LEPUS_CFUNC_generic_magic, JS_CONSOLE_##type); \
  DebuggerSetPropertyStr(ctx, console, name, cfunc);
  QJSDebuggerRegisterConsole(RegisterConsole)
#undef RegisterConsole

#define RegisterConsole2(func, name)              \
  cfunc = LEPUS_NewCFunction(ctx, func, name, 0); \
  DebuggerSetPropertyStr(ctx, console, name, cfunc);
      QJSDebuggerRegisterConsole2(RegisterConsole2)
#undef RegisterConsole2

          if (ctx->debugger_info &&
              LEPUS_IsNull(ctx->debugger_info->console.messages)) {
    LEPUS_HeapObjStore(ctx, &ctx->debugger_info->console.messages,
                       LEPUS_NewArray(ctx));
    ctx->debugger_info->console.length = 0;
    ctx->debugger_info->console.head = 0;
  }
}

// debugger initialize
void QJSDebuggerInitialize(LEPUSContext *ctx) {
  LEPUSRuntime *rt = ctx->rt;
  const char *biz_name = DEFAULT_BIZ_NAME;
  if (rt->rt_info) {
    biz_name = rt->rt_info;
  }
#ifdef ENABLE_PRIMJS_SNAPSHOT
  const char *module_name = rt->use_primjs ? MODULE_PRIMJS : MODULE_QUICK;
  MonitorEvent(MODULE_QUICK, biz_name, "QuickjsDebug", module_name);
#else
  MonitorEvent(MODULE_QUICK, biz_name, "QuickjsDebug", MODULE_QUICK);
#endif

  auto *&info = ctx->debugger_info;
  if (!info) {
    if (ctx->gc_enable) ctx->rt->collector_->SetForbidGC();
    info = new (ctx) LEPUSDebuggerInfo{ctx};
    if (ctx->gc_enable) ctx->rt->collector_->ResetForbidGC();
    JS_AddIntrinsicConsole(ctx);
  }
  info->ref_count++;
  return;
}

// when pause on debugger keyword, call this function to pause
void PauseOnDebuggerKeyword(LEPUSDebuggerInfo *info, const uint8_t *cur_pc) {
  LEPUSContext *ctx = info->ctx;
  // if already pause on this line due to step, skip this debugger keyword
  if (info->step_type) {
    int32_t line = -1;
    int64_t column = -1;
    int32_t script_id = 0;
    GetDebuggerCurrentLocation(ctx, cur_pc, line, column, script_id);

    auto &step_location = info->step_location;
    int32_t step_line = step_location.line;
    int32_t step_script_id = step_location.script_id;
    if (step_line == line && script_id == step_script_id) {
      return;
    }
  }
  SendPausedEvent(info, cur_pc, LEPUS_UNDEFINED, "debugCommand");
}

DebuggerStatus HandleStepOver(LEPUSDebuggerInfo *info, LEPUSContext *ctx,
                              const uint8_t *cur_pc) {
  // step over: stop if the line number is change or the depth is deeper. else
  // keep running
  int32_t line = -1;
  int64_t column = -1;
  int32_t script_id = 0;
  int32_t stack_depth = GetDebuggerStackDepth(ctx);
  GetDebuggerCurrentLocation(ctx, cur_pc, line, column, script_id);

  auto &step_location = info->step_location;
  int32_t step_line = step_location.line;
  int32_t step_script_id = step_location.script_id;
  int32_t step_depth = info->step_depth;

  // different script & no deeper stack: paused
  if (step_script_id != -1 && script_id != -1 && script_id != step_script_id &&
      stack_depth <= step_depth && !(line == 0 && column == 0)) {
    return JS_DEBUGGER_PAUSED;
  }

  // stack deeper: keep running
  if (stack_depth > step_depth || (line == 0 && column == 0)) {
    info->step_statement = false;
    info->next_statement_count = 0;
    return JS_DEBUGGER_RUN;
  }

  // same line: stack no deeper, statement start: pause after op_push_const &
  // op_drop
  if (info->step_statement) {
    info->step_statement = false;
    info->next_statement_count = 1;  // pass op_push_const statement
    goto done;
  }

  // pause at next pc after statement
  if (info->next_statement_count == 1) {
    info->next_statement_count = 2;  // pass op_drop
    goto done;
  }

  if (info->next_statement_count == 2) goto paused;

done:
  // different line, and stack no deeper: paused
  if (line != step_line && stack_depth <= step_depth) goto paused;
  if (line == step_line && stack_depth < step_depth) goto paused;

  return JS_DEBUGGER_RUN;

paused:
  return JS_DEBUGGER_PAUSED;
}

int32_t HandleStepIn(LEPUSDebuggerInfo *info, LEPUSContext *ctx,
                     const uint8_t *cur_pc) {
  // step in: paused when the depth changes, else process as StepOver
  if (info->step_depth == GetDebuggerStackDepth(ctx)) {
    return HandleStepOver(info, ctx, cur_pc);
  } else {
    return JS_DEBUGGER_PAUSED;
  }
}

DebuggerStatus HandleStepOut(LEPUSDebuggerInfo *info, LEPUSContext *ctx,
                             const uint8_t *cur_pc) {
  // step out: if depth is smaller, stop. else keep running
  int32_t stack_depth = GetDebuggerStackDepth(ctx);
  int32_t step_depth = info->step_depth;
  if (stack_depth >= step_depth) {
    return JS_DEBUGGER_RUN;
  }
  return JS_DEBUGGER_PAUSED;
}

/**
 * @brief handle stepping method
 */
static DebuggerStatus HandleStepping(LEPUSDebuggerInfo *info, LEPUSContext *ctx,
                                     const uint8_t *cur_pc) {
  SetDebuggerStepStatement(info, ctx, cur_pc);
  uint8_t step_type = info->step_type;
  int32_t res = JS_DEBUGGER_RUN;
  if (step_type == DEBUGGER_STEP_CONTINUE) {
    info->step_type = 0;
    goto running;
  } else if (step_type == DEBUGGER_STEP_IN) {
    res = HandleStepIn(info, ctx, cur_pc);
    if (res == JS_DEBUGGER_PAUSED) goto paused;
    goto running;
  } else if (step_type == DEBUGGER_STEP_OUT) {
    res = HandleStepOut(info, ctx, cur_pc);
    if (res == JS_DEBUGGER_PAUSED) goto paused;
    goto running;
  } else if (step_type == DEBUGGER_STEP) {
    res = HandleStepOver(info, ctx, cur_pc);
    if (res == JS_DEBUGGER_PAUSED) goto paused;
    goto running;
  }
paused:
  info->step_type = 0;
  info->step_statement = false;
  info->next_statement_count = 0;
  return JS_DEBUGGER_PAUSED;
running:
  return JS_DEBUGGER_RUN;
}

// true: continue running
// false: pause
bool DebuggerNeedProcess(LEPUSDebuggerInfo *info, LEPUSContext *ctx) {
  uint8_t step_type = info->step_type;
  const uint8_t *cur_pc = ctx->debugger_info->debugger_current_pc;
  if (step_type) {
    int32_t line = -1;
    int64_t column = -1;
    int32_t script_id = 0;
    GetDebuggerCurrentLocation(ctx, cur_pc, line, column, script_id);
    int32_t stack_depth = GetDebuggerStackDepth(ctx);

    auto &step_location = info->step_location;
    int32_t step_line = step_location.line, step_depth = info->step_depth,
            step_script_id = step_location.script_id;
    int64_t step_column = step_location.column;

    if ((stack_depth == step_depth && line == step_line &&
         column == step_column && script_id == step_script_id &&
         info->step_over_valid) ||
        (line == 0 && column == 0)) {
      return true;
    }
    info->step_over_valid = 0;
  }

  auto &break_map = info->break_bytecode_map;
  if (info->breakpoints_is_active && break_map.count(cur_pc)) {
    LEPUSValue bp_id = break_map[cur_pc];
    // find the right breakpoint
    int32_t bp_num = info->breakpoints_num;
    for (int32_t i = 0; i < bp_num; i++) {
      LEPUSBreakpoint *hit_bp = info->bps + i;
      if (!hit_bp) continue;
      LEPUSValue id_str = hit_bp->breakpoint_id;
      if (LEPUS_VALUE_GET_PTR(id_str) == LEPUS_VALUE_GET_PTR(bp_id) &&
          SatisfyCondition(info, ctx, hit_bp)) {
        // current position is a breakpoint
        PauseAtBreakpoint(info, hit_bp, cur_pc);
        return false;
      }
    }
  }

  // if not a breakpoint, handle stepping
  if (step_type && !HandleStepping(info, ctx, cur_pc)) {
    goto paused;
  }

  return true;

paused:
  SendPausedEvent(info, cur_pc, LEPUS_UNDEFINED, "debugCommand");
  return false;
}

// return current frame stack depth
uint32_t GetDebuggerStackDepth(LEPUSContext *ctx) {
  uint32_t stack_depth = 0;
  struct LEPUSStackFrame *sf = ctx->rt->current_stack_frame;
  while (sf != NULL) {
    sf = sf->prev_frame;
    stack_depth++;
  }
  return stack_depth;
}

// given current pc, return line and column number
void GetDebuggerCurrentLocation(LEPUSContext *ctx, const uint8_t *cur_pc,
                                int32_t &line, int64_t &column,
                                int32_t &script_id) {
  struct LEPUSStackFrame *sf = ctx->rt->current_stack_frame;
  if (!sf) return;
  GetCurrentLocation(ctx, sf, cur_pc, line, column, script_id);
}

/**
 * @brief construct scriptParsed message
 */
LEPUSValue GetMultiScriptParsedInfo(LEPUSContext *ctx,
                                    LEPUSScriptSource *script) {
  LEPUSValue script_parsed_params = LEPUS_NewObject(ctx);
  if (LEPUS_IsException(script_parsed_params)) {
    return LEPUS_UNDEFINED;
  }
  HandleScope func_scope(ctx, &script_parsed_params, HANDLE_TYPE_LEPUS_VALUE);
  int32_t script_id = script ? script->id : -1;
  LEPUSValue str = LEPUS_ToString(ctx, LEPUS_NewInt32(ctx, script_id));
  func_scope.PushHandle(&str, HANDLE_TYPE_LEPUS_VALUE);
  DebuggerSetPropertyStr(ctx, script_parsed_params, "scriptId", str);
  const char *url = script ? script->url : nullptr;
  const char *ret_url = "";
  int32_t has_source_url = 0;
  if (url && url[0] != '\0') {
    ret_url = url;
    has_source_url = 1;
  }
  str = LEPUS_NewString(ctx, ret_url);
  DebuggerSetPropertyStr(ctx, script_parsed_params, "url", str);
  DebuggerSetPropertyStr(ctx, script_parsed_params, "hasSourceURL",
                         LEPUS_NewBool(ctx, has_source_url));

  DebuggerSetPropertyStr(ctx, script_parsed_params, "startLine",
                         LEPUS_NewInt32(ctx, 0));
  DebuggerSetPropertyStr(
      ctx, script_parsed_params, "endLine",
      LEPUS_NewInt32(ctx, script ? script->end_line + 1 : 0));
  DebuggerSetPropertyStr(ctx, script_parsed_params, "startColumn",
                         LEPUS_NewInt32(ctx, 0));
  DebuggerSetPropertyStr(ctx, script_parsed_params, "endColumn",
                         LEPUS_NewInt32(ctx, 0));
  int32_t execution_context_id = GetExecutionContextId(ctx);
  DebuggerSetPropertyStr(ctx, script_parsed_params, "executionContextId",
                         LEPUS_NewInt32(ctx, execution_context_id));
  const char *script_hash = script ? script->hash : nullptr;
  if (script_hash) {
    str = LEPUS_NewString(ctx, script_hash);
    DebuggerSetPropertyStr(ctx, script_parsed_params, "hash", str);
  }
  const char *script_source = script ? script->source : nullptr;
  DebuggerSetPropertyStr(
      ctx, script_parsed_params, "length",
      LEPUS_NewInt32(ctx, script_source ? (int32_t)strlen(script_source) : 0));
  DebuggerSetPropertyStr(
      ctx, script_parsed_params, "scriptLanguage",
      LEPUS_DupValue(ctx, ctx->debugger_info->literal_pool.capital_javascript));
  const char *source_map_url = script->source_map_url;

  if (!source_map_url) {
    source_map_url = "";
  }
  str = LEPUS_NewString(ctx, source_map_url);
  DebuggerSetPropertyStr(ctx, script_parsed_params, "sourceMapURL", str);

  return script_parsed_params;
}

// stop at first bytecode
void HandleStopAtEntry(DebuggerParams *debugger_options) {
  HandlePauseOnNextStatement(debugger_options->ctx);
}

// pause on next statement
void HandlePauseOnNextStatement(LEPUSContext *ctx) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  info->pause_on_next_statement = false;
  SendPausedEvent(info, ctx->debugger_info->debugger_current_pc,
                  LEPUS_UNDEFINED,
                  info->pause_on_next_statement_reason
                      ? info->pause_on_next_statement_reason
                      : "stopAtEntry");
  if (info->pause_on_next_statement_reason && !ctx->rt->gc_enable) {
    LEPUS_FreeCString(ctx, info->pause_on_next_statement_reason);
  }
  info->pause_on_next_statement_reason = nullptr;
}

/**
 * @brief handle "Debugger.enable"
 */
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-enable
void HandleEnable(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSValue message = debugger_options->message;
    LEPUSDebuggerInfo *info = ctx->debugger_info;

    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    DebuggerSetPropertyStr(ctx, result, "debuggerId",
                           LEPUS_DupValue(ctx, info->literal_pool.minus_one));

    LEPUSValue view_id_val = LEPUS_GetPropertyStr(ctx, message, "view_id");
    int32_t view_id = -1;
    if (!LEPUS_IsUndefined(view_id_val)) {
      LEPUS_ToInt32(ctx, &view_id, view_id_val);
      if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, view_id_val);
    }

    bool is_already_enabled = false;
    bool is_paused = false;
    info->breakpoints_is_active_before = info->breakpoints_is_active = 1;
    if (view_id != -1) {
      // get if session is enabled and if session is paused
      GetSessionState(ctx, view_id, &is_already_enabled, &is_paused);
      // set session enable state
      SetSessionEnableState(ctx, view_id, DEBUGGER_ENABLE);
    } else {
      is_already_enabled = !!(info->is_debugger_enabled);
    }
    // send response for debugger.enable
    SendResponse(ctx, message, result);
    // if the session is already enabled, do not send Debugger.scriptParsed
    // event
    if (!is_already_enabled) {
      JS_AttachDebugger(ctx);
      info->is_debugger_enabled += 1;
      int32_t script_num = info->script_num;
      for (int32_t index = 0; index < script_num; ++index) {
        LEPUSScriptSource *script = GetScriptByIndex(ctx, index);
        if (!script) continue;
        const char *url = script ? script->url : nullptr;
        if (url && strcmp(url, "<input>") == 0) {
          continue;
        }
        SendScriptParsedNotificationWithViewID(ctx, script, view_id);
      }
    }
    // if the session is paused, send Debugger.paused event
    if (is_paused) {
      SendPausedEventWithoutPause(ctx, info,
                                  ctx->debugger_info->debugger_current_pc,
                                  LEPUS_UNDEFINED, "debugCommand", view_id);
    }
  }
}

// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-setSkipAllPauses
void HandleSkipAllPauses(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSValue message = debugger_options->message;
    LEPUSDebuggerInfo *info = ctx->debugger_info;
    LEPUSValue params = LEPUS_GetPropertyStr(ctx, message, "params");
    LEPUSValue params_skip = LEPUS_GetPropertyStr(ctx, params, "skip");
    int32_t is_skip = LEPUS_VALUE_GET_BOOL(params_skip);
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, params);
    if (is_skip) {
      info->breakpoints_is_active = 0;
      info->exception_breakpoint = 0;
    } else {
      info->breakpoints_is_active = info->breakpoints_is_active_before;
      info->exception_breakpoint = info->exception_breakpoint_before;
    }
    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    SendResponse(ctx, message, result);
  }
}

/**
 * @brief handle "Debugger.getScriptSource" protocol
 */
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-getScriptSource
void HandleGetScriptSource(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSValue message = debugger_options->message;
    if (!CheckEnable(ctx, message, DEBUGGER_ENABLE)) return;
    LEPUSValue params = LEPUS_GetPropertyStr(ctx, message, "params");
    LEPUSValue params_scriptId = LEPUS_GetPropertyStr(ctx, params, "scriptId");
    int32_t script_id;
    LEPUS_ToInt32(ctx, &script_id, params_scriptId);
    if (!ctx->rt->gc_enable) {
      LEPUS_FreeValue(ctx, params_scriptId);
      LEPUS_FreeValue(ctx, params);
    }

    const char *script_source = GetScriptSourceByScriptId(ctx, script_id);

    if (script_source) {
      LEPUSValue result = LEPUS_NewObject(ctx);
      if (LEPUS_IsException(result)) {
        return;
      }
      HandleScope block_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
      LEPUSValue str = LEPUS_NewString(ctx, script_source);
      block_scope.PushHandle(&str, HANDLE_TYPE_LEPUS_VALUE);
      DebuggerSetPropertyStr(ctx, result, "scriptSource", str);
      SendResponse(ctx, message, result);
    }
  }
}

/**
 * @brief handle "Debugger.pause" protocol
 */
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-pause
void HandlePause(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSDebuggerInfo *info = ctx->debugger_info;
    LEPUSValue message = debugger_options->message;
    if (!CheckEnable(ctx, message, DEBUGGER_ENABLE)) return;
    const uint8_t *cur_pc = ctx->debugger_info->debugger_current_pc;
    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    SendResponse(ctx, message, result);
    if (!ctx->rt->current_stack_frame) return;
    SendPausedEvent(info, cur_pc, LEPUS_UNDEFINED, "other");
  }
}

void DeleteConsoleMessageWithURL(LEPUSContext *ctx, const char *url) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (!info) {
    return;
  }
  LEPUSValue msg = info->console.messages;
  int32_t msg_len = info->console.length;
  LEPUSValue new_msg = LEPUS_NewArray(ctx);
  int32_t new_msg_len = 0;
  HandleScope func_scope(ctx, &new_msg, HANDLE_TYPE_LEPUS_VALUE);

  for (int32_t i = 0; i < msg_len; i++) {
    uint32_t idx = GetConsoleMessageIndex(info->console, i);
    LEPUSValue console_message = LEPUS_GetPropertyUint32(ctx, msg, idx);
    if (!LEPUS_IsUndefined(console_message)) {
      LEPUSValue url_val = LEPUS_GetPropertyStr(ctx, console_message, "url");
      if (!LEPUS_IsUndefined(url_val)) {
        const char *url_str = LEPUS_ToCString(ctx, url_val);
        if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, url_val);
        if (strcmp(url, url_str) != 0) {
          LEPUS_SetPropertyUint32(ctx, new_msg, new_msg_len++,
                                  LEPUS_DupValue(ctx, console_message));
        }
        if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, url_str);
      } else {
        LEPUS_SetPropertyUint32(ctx, new_msg, new_msg_len++,
                                LEPUS_DupValue(ctx, console_message));
      }
      if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, console_message);
    }
  }
  if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, msg);
  InvalidateAllConsoleMessageSlots(info->console);
  LEPUS_HeapObjStore(ctx, &info->console.messages, new_msg);
  info->console.length = new_msg_len;
  info->console.head = 0;
}

/**
 * @brief send console-message notification to devtools frontend
 * ref:
 * https://chromedevtools.github.io/devtools-protocol/tot/Runtime/#event-consoleAPICalled
 */
void SendConsoleAPICalledNotification(LEPUSContext *ctx, LEPUSValue *msg) {
  uint32_t argc = LEPUS_GetLength(ctx, *msg);
  LEPUSValue params = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &params, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue args = LEPUS_NewArray(ctx);
  func_scope.PushHandle(&args, HANDLE_TYPE_LEPUS_VALUE);
  DebuggerSetPropertyStr(ctx, params, "type",
                         LEPUS_GetPropertyStr(ctx, *msg, "tag"));
  int32_t execution_context_id = GetExecutionContextId(ctx);
  DebuggerSetPropertyStr(ctx, params, "executionContextId",
                         LEPUS_NewInt32(ctx, execution_context_id));
  DebuggerSetPropertyStr(ctx, params, "timestamp",
                         LEPUS_GetPropertyStr(ctx, *msg, "timestamp"));
  DebuggerSetPropertyStr(ctx, params, "args", args);
  LEPUSValue stack_trace = LEPUS_GetPropertyStr(ctx, *msg, "stackTrace");
  if (!LEPUS_IsUndefined(stack_trace)) {
    DebuggerSetPropertyStr(ctx, params, "stackTrace", stack_trace);
  }
  LEPUSValue url = LEPUS_GetPropertyStr(ctx, *msg, "url");
  if (!LEPUS_IsUndefined(url)) {
    DebuggerSetPropertyStr(ctx, params, "url", url);
  }

  LEPUSValue v2 = LEPUS_UNDEFINED;
  func_scope.PushHandle(&v2, HANDLE_TYPE_LEPUS_VALUE);
  for (int idx = 0; idx < argc; idx++) {
    LEPUSValue v = LEPUS_GetPropertyUint32(ctx, *msg, idx);
    v2 = GetConsoleRemoteObject(ctx, v, 0, 0,
                                static_cast<uint32_t>(idx));  // free v
    LEPUS_SetPropertyUint32(ctx, args, idx, v2);
  }
  SendNotification(ctx, "Runtime.consoleAPICalled", params, -1);
}

/**
 * @brief use this function to handle "Debugger.stepInto", "Debugger.stepOver",
 * "Debugger.stepOut" etc
 */
void HandleStep(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  LEPUSValue message = debugger_options->message;
  if (!CheckEnable(ctx, message, DEBUGGER_ENABLE)) return;
  const uint8_t *cur_pc = ctx->debugger_info->debugger_current_pc;
  uint8_t step_mode = debugger_options->type;
  if (ctx) {
    LEPUSDebuggerInfo *info = ctx->debugger_info;
    info->step_type = step_mode;
    if (step_mode) {
      info->step_over_valid = 1;
    }
    // record the location and stack depth
    int32_t line = -1;
    int64_t column = -1;
    int32_t script_id = 0;
    int32_t stack_depth = GetDebuggerStackDepth(ctx);
    GetDebuggerCurrentLocation(ctx, cur_pc, line, column, script_id);

    info->step_location.line = line;
    info->step_location.column = column;
    info->step_location.script_id = script_id;
    info->step_depth = stack_depth;

    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    SendResponse(ctx, message, result);

    LEPUSValue resumed_params = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(resumed_params)) {
      return;
    }
    func_scope.PushHandle(&resumed_params, HANDLE_TYPE_LEPUS_VALUE);
    // continue running
    // send "Debugger.resumed" event
    // ref:
    // https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#event-resumed
    SendNotification(ctx, "Debugger.resumed", resumed_params);
    QuitMessageLoopOnPause(ctx);
  }
}

/**
 * @brief handle "Debugger.resume" protocol
 */
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-resume
void HandleResume(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSValue message = debugger_options->message;
    if (!CheckEnable(ctx, message, DEBUGGER_ENABLE)) return;
    const uint8_t *cur_pc = ctx->debugger_info->debugger_current_pc;
    LEPUSDebuggerInfo *info = ctx->debugger_info;
    info->step_type = DEBUGGER_STEP_CONTINUE;
    info->step_over_valid = 1;
    int32_t line = -1;
    int64_t column = -1;
    int32_t script_id = 0;
    GetDebuggerCurrentLocation(ctx, cur_pc, line, column, script_id);

    info->step_location.line = line;
    info->step_location.column = column;
    info->step_location.script_id = script_id;
    info->step_depth = GetDebuggerStackDepth(ctx);

    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    SendResponse(ctx, message, result);

    LEPUSValue resumed_params = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(resumed_params)) {
      return;
    }
    func_scope.PushHandle(&resumed_params, HANDLE_TYPE_LEPUS_VALUE);
    // send "Debugger.resumed" event
    // ref:
    // https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#event-resumed
    SendNotification(ctx, "Debugger.resumed", resumed_params);
    QuitMessageLoopOnPause(ctx);
  }
}

/**
 * @brief if there is an exception, send paused event
 */
void HandleSetPauseOnExceptions(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSValue message = debugger_options->message;
    LEPUSDebuggerInfo *info = ctx->debugger_info;
    LEPUSValue params = LEPUS_GetPropertyStr(ctx, message, "params");
    LEPUSValue params_state = LEPUS_GetPropertyStr(ctx, params, "state");
    const char *state = LEPUS_ToCString(ctx, params_state);
    if (!ctx->rt->gc_enable) {
      LEPUS_FreeValue(ctx, params);
      LEPUS_FreeValue(ctx, params_state);
    }
    if (state) {
      if (strcmp("uncaught", state) == 0 || strcmp("all", state) == 0) {
        info->exception_breakpoint_before = info->exception_breakpoint = 1;
      } else if (strcmp("none", state) == 0) {
        info->exception_breakpoint_before = info->exception_breakpoint = 0;
      }
      if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, state);

      LEPUSValue result = LEPUS_NewObject(ctx);
      if (LEPUS_IsException(result)) {
        return;
      }
      HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
      SendResponse(ctx, message, result);
    }
  }
}

/**
 * @brief handle "Debugger.disable"
 */
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-disable
void HandleDisable(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSDebuggerInfo *info = ctx->debugger_info;
    LEPUSValue message = debugger_options->message;
    if (!CheckEnable(ctx, message, DEBUGGER_ENABLE)) return;
    // end debugging mode
    // when get debugger.disable, quit pause
    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    LEPUSValue view_id_val = LEPUS_GetPropertyStr(ctx, message, "view_id");
    int32_t view_id = -1;
    LEPUSValue val;
    if (!LEPUS_IsUndefined(view_id_val)) {
      LEPUS_ToInt32(ctx, &view_id, view_id_val);
    }
    bool is_already_enabled = false;
    bool is_paused = false;

    if (view_id != -1) {
      GetSessionState(ctx, view_id, &is_already_enabled, &is_paused);
      if (is_already_enabled) {
        info->is_debugger_enabled -= 1;
      }
      // set session enable state
      SetSessionEnableState(ctx, view_id, DEBUGGER_DISABLE);
    } else {
      if (info->is_debugger_enabled) {
        info->is_debugger_enabled -= 1;
      }
      val = LEPUS_NewObject(ctx);
      func_scope.PushHandle(&val, HANDLE_TYPE_LEPUS_VALUE);
      SendNotification(ctx, "Debugger.resumed", val);
      QuitMessageLoopOnPause(ctx);
    }
    SendResponse(ctx, message, result);
  }
}

// free debugger
void QJSDebuggerFree(LEPUSContext *ctx) {
  auto *&info = ctx->debugger_info;
  if (!info || --info->ref_count > 0) return;
  delete info;
  info = nullptr;
  return;
}

// process protocol message sent here when then paused
void ProcessPausedMessages(LEPUSContext *ctx, const char *message) {
  LEPUSDebuggerInfo *info = ctx->debugger_info;
  if (!info) return;
  if (message && message[0] != '\0') {
    PushBackQueue(GetDebuggerMessageQueue(info), message);
  }
  ProcessProtocolMessages(info);
}

// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-setAsyncCallStackDepth
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Runtime/#method-setAsyncCallStackDepth
void HandleSetAsyncCallStackDepth(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (ctx) {
    LEPUSValue message = debugger_options->message;
    if (!CheckEnable(ctx, message, DEBUGGER_ENABLE) &&
        !CheckEnable(ctx, message, RUNTIME_ENABLE))
      return;
    LEPUSValue param = LEPUS_GetPropertyStr(ctx, message, "params");
    LEPUSValue param_max_depth = LEPUS_GetPropertyStr(ctx, param, "maxDepth");

    int32_t max_depth = 0;
    LEPUS_ToInt32(ctx, &max_depth, param_max_depth);
    ctx->debugger_info->max_async_call_stack_depth = max_depth;
    if (!ctx->rt->gc_enable) {
      LEPUS_FreeValue(ctx, param);
      LEPUS_FreeValue(ctx, param_max_depth);
    }
    LEPUSValue result = LEPUS_NewObject(ctx);
    if (LEPUS_IsException(result)) {
      return;
    }
    HandleScope func_scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    SendResponse(ctx, message, result);
  }
}

// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#type-Location
LEPUSValue GetLocation(LEPUSContext *ctx, int32_t line, int64_t column,
                       int32_t script_id) {
  LEPUSValue ret = LEPUS_NewObject(ctx);
  HandleScope func_scope(ctx, &ret, HANDLE_TYPE_LEPUS_VALUE);
  DebuggerSetPropertyStr(ctx, ret, "lineNumber", LEPUS_NewInt32(ctx, line));
  DebuggerSetPropertyStr(ctx, ret, "columnNumber", LEPUS_NewInt64(ctx, column));
  LEPUSValue column_num = LEPUS_NewInt32(ctx, script_id);
  LEPUSValue str = LEPUS_ToString(ctx, column_num);
  func_scope.PushHandle(&str, HANDLE_TYPE_LEPUS_VALUE);
  DebuggerSetPropertyStr(ctx, ret, "scriptId", str);
  return ret;
}

static bool IsValidDebuggerIdentifier(const char *s) {
  if (!s || s[0] == '\0') return false;
  uint32_t first_cp = 0;
  const uint8_t *p = reinterpret_cast<const uint8_t *>(s);
  if (*p < 0x80) {
    first_cp = *p++;
    if (!((first_cp >= 'a' && first_cp <= 'z') ||
          (first_cp >= 'A' && first_cp <= 'Z') || first_cp == '_' ||
          first_cp == '$')) {
      return false;
    }
  } else {
    first_cp = unicode_from_utf8(p, UTF8_CHAR_LEN_MAX, &p);
    if (!lre_js_is_ident_first(first_cp)) return false;
  }
  while (*p != '\0') {
    if (*p < 0x80) {
      uint8_t ch = *p++;
      if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '$')) {
        return false;
      }
    } else {
      uint32_t cp = unicode_from_utf8(p, UTF8_CHAR_LEN_MAX, &p);
      if (!lre_js_is_ident_next(cp)) return false;
    }
  }
  return true;
}

static bool ParseNonNegativeInt(const char *s, int32_t *out) {
  if (!s || s[0] < '0' || s[0] > '9') return false;
  char *end_ptr = nullptr;
  unsigned long val = strtoul(s, &end_ptr, 10);
  if (!end_ptr || *end_ptr != '\0' || val > INT32_MAX) return false;
  *out = static_cast<int32_t>(val);
  return true;
}

static void SetDebuggerSlotValue(LEPUSContext *ctx, LEPUSValue *slot,
                                 LEPUSValue new_val) {
  if (!slot) return;
  if (ctx->rt->gc_enable) {
    LEPUS_HeapObjStore(ctx, slot, new_val);
  } else {
    LEPUSValue old_val = *slot;
    *slot = LEPUS_DupValue(ctx, new_val);
    LEPUS_FreeValue(ctx, old_val);
  }
}

static bool ExtractCallArgumentValue(LEPUSContext *ctx,
                                     LEPUSValue param_new_value,
                                     LEPUSValue *out_value) {
  if (!LEPUS_IsObject(param_new_value)) return false;
  LEPUSValue param_obj_id =
      LEPUS_GetPropertyStr(ctx, param_new_value, "objectId");
  if (!LEPUS_IsUndefined(param_obj_id)) {
    bool ok = false;
    if (LEPUS_IsString(param_obj_id)) {
      const char *oid_str = LEPUS_ToCString(ctx, param_obj_id);
      if (oid_str) {
        uint64_t oid = 0;
        bool is_scope = false;
        LEPUSValue resolved = GetObjFromObjectId(ctx, oid_str, &oid, &is_scope);
        if (!is_scope && !LEPUS_IsUndefined(resolved)) {
          *out_value = resolved;
          ok = true;
        } else if (!ctx->rt->gc_enable) {
          LEPUS_FreeValue(ctx, resolved);
        }
        if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, oid_str);
      }
    }
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, param_obj_id);
    return ok;
  }

  LEPUSValue param_unser =
      LEPUS_GetPropertyStr(ctx, param_new_value, "unserializableValue");
  if (!LEPUS_IsUndefined(param_unser)) {
    bool ok = false;
    if (LEPUS_IsString(param_unser)) {
      const char *u_str = LEPUS_ToCString(ctx, param_unser);
      if (u_str) {
        if (strcmp(u_str, "NaN") == 0) {
          *out_value = LEPUS_NAN;
          ok = true;
        } else if (strcmp(u_str, "Infinity") == 0) {
          *out_value = LEPUS_NewFloat64(ctx, INFINITY);
          ok = true;
        } else if (strcmp(u_str, "-Infinity") == 0) {
          *out_value = LEPUS_NewFloat64(ctx, -INFINITY);
          ok = true;
        } else if (strcmp(u_str, "-0") == 0) {
          *out_value = LEPUS_NewFloat64(ctx, -0.0);
          ok = true;
        }
        if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, u_str);
      }
    }
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, param_unser);
    return ok;
  }

  JSAtom value_atom = LEPUS_NewAtom(ctx, "value");
  int has_val = (value_atom != JS_ATOM_NULL)
                    ? LEPUS_HasProperty(ctx, param_new_value, value_atom)
                    : -1;
  if (!ctx->rt->gc_enable && value_atom != JS_ATOM_NULL) {
    LEPUS_FreeAtom(ctx, value_atom);
  }
  if (has_val < 0) {
    LEPUS_FreeValue(ctx, LEPUS_GetException(ctx));
    return false;
  }
  if (has_val == 0) {
    *out_value = LEPUS_UNDEFINED;
    return true;
  }
  LEPUSValue raw_val = LEPUS_GetPropertyStr(ctx, param_new_value, "value");
  if (LEPUS_IsException(raw_val)) {
    LEPUS_FreeValue(ctx, LEPUS_GetException(ctx));
    return false;
  }
  HandleScope block_scope(ctx, &raw_val, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue copied = LEPUS_DeepCopy(ctx, raw_val);
  if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, raw_val);
  if (LEPUS_IsException(copied)) {
    LEPUS_FreeValue(ctx, LEPUS_GetException(ctx));
    return false;
  }
  *out_value = copied;
  return true;
}

// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Debugger/#method-setVariableValue
void HandleSetVariableValue(DebuggerParams *debugger_options) {
  LEPUSContext *ctx = debugger_options->ctx;
  if (!ctx) return;
  LEPUSValue message = debugger_options->message;
  if (!CheckEnable(ctx, message, DEBUGGER_ENABLE)) return;

  LEPUSValue params = LEPUS_GetPropertyStr(ctx, message, "params");
  HandleScope func_scope(ctx, &params, HANDLE_TYPE_LEPUS_VALUE);
  if (!LEPUS_IsObject(params)) {
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, params);
    LEPUSValue result = LEPUS_NewObject(ctx);
    func_scope.PushHandle(&result, HANDLE_TYPE_LEPUS_VALUE);
    SendResponse(ctx, message, result);
    return;
  }

  LEPUSValue param_scope_num = LEPUS_GetPropertyStr(ctx, params, "scopeNumber");
  LEPUSValue param_var_name = LEPUS_GetPropertyStr(ctx, params, "variableName");
  LEPUSValue param_new_value = LEPUS_GetPropertyStr(ctx, params, "newValue");
  LEPUSValue param_frame_id = LEPUS_GetPropertyStr(ctx, params, "callFrameId");
  func_scope.PushHandle(&param_scope_num, HANDLE_TYPE_LEPUS_VALUE);
  func_scope.PushHandle(&param_var_name, HANDLE_TYPE_LEPUS_VALUE);
  func_scope.PushHandle(&param_new_value, HANDLE_TYPE_LEPUS_VALUE);
  func_scope.PushHandle(&param_frame_id, HANDLE_TYPE_LEPUS_VALUE);

  int32_t scope_num = -1;
  bool scope_ok = LEPUS_IsNumber(param_scope_num) &&
                  (LEPUS_ToInt32(ctx, &scope_num, param_scope_num) == 0) &&
                  scope_num >= 0;
  const char *variable_name = LEPUS_IsString(param_var_name)
                                  ? LEPUS_ToCString(ctx, param_var_name)
                                  : nullptr;
  const char *frame_id_str = LEPUS_IsString(param_frame_id)
                                 ? LEPUS_ToCString(ctx, param_frame_id)
                                 : nullptr;
  func_scope.PushHandle(reinterpret_cast<void *>(&variable_name),
                        HANDLE_TYPE_CSTRING);
  func_scope.PushHandle(reinterpret_cast<void *>(&frame_id_str),
                        HANDLE_TYPE_CSTRING);

  int32_t frame_index = -1;
  LEPUSValue new_val = LEPUS_UNDEFINED;
  func_scope.PushHandle(&new_val, HANDLE_TYPE_LEPUS_VALUE);

  if (scope_ok && IsValidDebuggerIdentifier(variable_name) &&
      ParseNonNegativeInt(frame_id_str, &frame_index) &&
      ExtractCallArgumentValue(ctx, param_new_value, &new_val)) {
    JSAtom var_atom = LEPUS_NewAtom(ctx, variable_name);
    if (var_atom != JS_ATOM_NULL) {
      func_scope.PushLEPUSAtom(var_atom);
      LEPUSStackFrame *sf = ctx->rt->current_stack_frame;
      for (int32_t cur = 0; sf && cur < frame_index; ++cur) {
        sf = sf->prev_frame;
      }
      if (sf) {
        // The scope chain is local, then one closure scope when the frame's
        // function captures variables, then global; see GetScopeChain.
        int32_t closure_size = HasClosureVariables(ctx, frame_index) ? 1 : 0;
        if (scope_num == 0) {
          LEPUSObject *f = LEPUS_VALUE_IS_OBJECT(sf->cur_func)
                               ? LEPUS_VALUE_GET_OBJ(sf->cur_func)
                               : nullptr;
          if (f && lepus_class_has_bytecode(f->class_id)) {
            LEPUSFunctionBytecode *b = f->u.func.function_bytecode;
            if (b && b->vardefs) {
              LEPUSValue *matched_slot = nullptr;
              bool is_const = false;
              for (uint32_t i = 0; i < b->arg_count + b->var_count; ++i) {
                JSBytecodeVarDef *vd = b->vardefs + i;
                if (vd->var_name != var_atom) continue;
                LEPUSValue *slot =
                    (i < b->arg_count)
                        ? (sf->arg_buf ? &sf->arg_buf[i] : nullptr)
                        : (sf->var_buf ? &sf->var_buf[i - b->arg_count]
                                       : nullptr);
                if (!slot) continue;
                if (!matched_slot || !LEPUS_IsUninitialized(*slot)) {
                  matched_slot = slot;
                  is_const = vd->is_const;
                }
              }
              if (matched_slot && !is_const &&
                  !LEPUS_IsUninitialized(*matched_slot)) {
                SetDebuggerSlotValue(ctx, matched_slot, new_val);
              }
            }
          }
        } else if (scope_num == 1 && closure_size == 1) {
          // Captured variables are reached through the frame's own function,
          // never through its callers.
          LEPUSObject *f = LEPUS_VALUE_IS_OBJECT(sf->cur_func)
                               ? LEPUS_VALUE_GET_OBJ(sf->cur_func)
                               : nullptr;
          if (f && lepus_class_has_bytecode(f->class_id)) {
            LEPUSFunctionBytecode *b = f->u.func.function_bytecode;
            for (int32_t i = 0; b && i < b->closure_var_count; ++i) {
              LEPUSClosureVar *cvar = b->closure_var + i;
              if (cvar->var_name != var_atom) continue;
              if (!cvar->is_const && f->u.func.var_refs &&
                  f->u.func.var_refs[i]) {
                JSVarRef *var_ref = f->u.func.var_refs[i];
#ifdef ENABLE_COMPATIBLE_MM
                LEPUSValue *slot =
                    ctx->rt->gc_enable
                        ? js_var_ref_gc_pvalue(js_var_ref_gc(var_ref))
                        : var_ref->pvalue;
#else
                LEPUSValue *slot = var_ref->pvalue;
#endif
                if (slot && !LEPUS_IsUninitialized(*slot)) {
                  SetDebuggerSlotValue(ctx, slot, new_val);
                }
              }
              break;
            }
          }
        } else if (scope_num == 1 + closure_size) {
          if (LEPUS_SetGlobalVar(ctx, var_atom, LEPUS_DupValue(ctx, new_val),
                                 0) < 0) {
            LEPUS_FreeValue(ctx, LEPUS_GetException(ctx));
          }
        }
      }
      if (!ctx->rt->gc_enable) LEPUS_FreeAtom(ctx, var_atom);
    }
  }

  if (!ctx->rt->gc_enable) {
    LEPUS_FreeValue(ctx, new_val);
    if (frame_id_str) LEPUS_FreeCString(ctx, frame_id_str);
    if (variable_name) LEPUS_FreeCString(ctx, variable_name);
    LEPUS_FreeValue(ctx, param_frame_id);
    LEPUS_FreeValue(ctx, param_new_value);
    LEPUS_FreeValue(ctx, param_var_name);
    LEPUS_FreeValue(ctx, param_scope_num);
    LEPUS_FreeValue(ctx, params);
  }

  LEPUSValue result = LEPUS_NewObject(ctx);
  func_scope.PushHandle(&result, HANDLE_TYPE_LEPUS_VALUE);
  SendResponse(ctx, message, result);
}

QJS_HIDE void GetConsoleMessages(LEPUSContext *ctx) {
  auto *info = ctx->debugger_info;
  if (info == nullptr) return;

  auto all_msg = info->console.messages;
  auto length = info->console.length;

  for (int32_t i = 0; i < length; ++i) {
    uint32_t idx = GetConsoleMessageIndex(info->console, i);
    auto message = LEPUS_GetPropertyUint32(ctx, all_msg, idx);
    if (LEPUS_VALUE_IS_OBJECT(message)) {
      OnConsoleMessageInspect(ctx, message, idx);
    }
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, message);
  }
  return;
}

void SetContextConsoleInspect(LEPUSContext *ctx, bool enable) {
  ctx->console_inspect = enable;
  if (enable) {
    GetConsoleMessages(ctx);
  }
  return;
}

QJS_STATIC void OnConsoleMessageInspect(LEPUSContext *ctx, LEPUSValue message,
                                        uint32_t message_slot) {
  LEPUSValue console_protocol = LEPUS_NewObject(ctx);
  HandleScope func_scope{ctx, &console_protocol, HANDLE_TYPE_LEPUS_VALUE};
  /*
  {
    type: "log", // "error"...
    args: [
      {
        type: string,
        objectid: string
        ....
      }
    ]
  }
  */

  LEPUS_SetPropertyStr(ctx, console_protocol, "type",
                       LEPUS_GetPropertyStr(ctx, message, "tag"));
  uint32_t length = LEPUS_GetLength(ctx, message);
  LEPUSValue console_message = LEPUS_NewArray(ctx);
  func_scope.PushHandle(&console_message, HANDLE_TYPE_LEPUS_VALUE);
  ScopedConsoleMessageSlot console_scope(ctx, message_slot);
  for (uint32_t i{0}; i < length; ++i) {
    LEPUSValue argv = LEPUS_GetPropertyUint32(ctx, message, i);
    // argv is freed by GetConsoleRemoteObject
    LEPUSValue remote_obj = GetConsoleRemoteObject(ctx, argv, false, false, i);
    HandleScope block_scope{ctx, &remote_obj, HANDLE_TYPE_LEPUS_VALUE};
    LEPUS_SetPropertyUint32(ctx, console_message, i, remote_obj);
  }
  LEPUS_SetPropertyStr(ctx, console_protocol, "args", console_message);
  auto url_val = LEPUS_GetPropertyStr(ctx, message, "url");
  func_scope.PushHandle(&url_val, HANDLE_TYPE_LEPUS_VALUE);
  const char *url_str = LEPUS_ToCString(ctx, url_val);
  func_scope.PushHandle(&url_str, HANDLE_TYPE_CSTRING);
  if (auto cb = ctx->rt->debugger_callbacks_.on_console_message) {
    cb(ctx, console_protocol, url_str);
  }
  if (!ctx->rt->gc_enable) {
    LEPUS_FreeValue(ctx, url_val);
    LEPUS_FreeValue(ctx, console_protocol);
    LEPUS_FreeCString(ctx, url_str);
  }
  return;
}

LEPUSDebuggerInfo::LEPUSDebuggerInfo(LEPUSContext *ctx_) : ctx{ctx_} {
  HandleScope func_scope{ctx, this, HANDLE_TYPE_DIR_HEAP_OBJ};
  init_list_head(&script_list);
  init_list_head(&bytecode_list);
  LEPUS_HeapObjStore(ctx, &running_state.get_properties_array,
                     LEPUS_NewArray(ctx));
  LEPUS_HeapObjStore(ctx, &object_group_registry, LEPUS_NewObject(ctx));
  message_queue = InitQueue();
  InitializeStringPool(this);
  InitializeFixedShapeObj(this);
  debugger_current_pc = nullptr;

  if (auto *check_connect = ctx->rt->debugger_callbacks_.is_devtool_on) {
    if (check_connect(ctx->rt)) {
      JS_AttachDebugger(ctx_);
    }
  }
  return;
}

QJS_HIDE void DebuggerFreeScript(LEPUSContext *ctx, LEPUSScriptSource *script) {
  ctx->debugger_info->script_num--;
  LEPUSRuntime *rt = ctx->rt;
  list_del(&script->link);

  // Nullify script pointers in bytecode_list to prevent dangling references
  struct list_head *el, *el1;
  list_for_each_safe(el, el1, &ctx->debugger_info->bytecode_list) {
    LEPUSFunctionBytecode *b = list_entry(el, LEPUSFunctionBytecode, link);
    if (b->script == script) {
      b->script = nullptr;
    }
  }

  if (ctx->gc_enable) return;
  lepus_free_rt(rt, script->url);
  lepus_free_rt(rt, script->source);
  lepus_free_rt(rt, script->hash);
  lepus_free_rt(rt, script->source_map_url);
  lepus_free_rt(rt, script);
}

// for shared context qjs debugger: delete qjs debugger script by URL
void DeleteScriptByURL(LEPUSContext *ctx, const char *filename) {
  if (!ctx || !ctx->debugger_info || !filename) return;
  struct list_head *el, *el1;
  list_for_each_safe(el, el1, &ctx->debugger_info->script_list) {
    auto script = list_entry(el, LEPUSScriptSource, link);
    if (script->url && strcmp(script->url, filename) == 0) {
      DebuggerFreeScript(ctx, script);
    }
  }
}

static void FreeDebuggerScriptAndBytecodeList(LEPUSContext *ctx) {
  struct list_head *el, *el1;
  list_for_each_safe(el, el1, &ctx->debugger_info->script_list) {
    LEPUSScriptSource *script = list_entry(el, LEPUSScriptSource, link);
    DebuggerFreeScript(ctx, script);
  }
  list_for_each_safe(el, el1, &ctx->debugger_info->bytecode_list) {
    list_del(el);
  }
}

LEPUSDebuggerInfo::~LEPUSDebuggerInfo() {
  FreeDebuggerScriptAndBytecodeList(ctx);
  if (auto *qjs_queue = message_queue) {
    DeleteQueue(qjs_queue);
  }

  int32_t bp_num = breakpoints_num;
  for (int32_t i = 0; i < bp_num; i++) {
    DeleteBreakpoint(this, i);
  }
  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, debugger_name);
    lepus_free(ctx, source_code);
    lepus_free(ctx, bps);
    if (pause_on_next_statement_reason) {
      LEPUS_FreeCString(ctx, pause_on_next_statement_reason);
    }
    LEPUS_FreeValue(ctx, running_state.get_properties_array);
    LEPUS_FreeValue(ctx, object_group_registry);
    LEPUS_FreeValue(ctx, console.messages);
    FreeFixedShapeObj(this);
    FreeStringPool(this);
  }
  JS_DetachDebugger(ctx);
  return;
}

void *LEPUSDebuggerInfo::operator new(std::size_t size, LEPUSContext *ctx) {
  return lepus_malloc(ctx, size, ALLOC_TAG_WITHOUT_PTR);
}

void LEPUSDebuggerInfo::operator delete(void *ptr) {
  auto *info = static_cast<LEPUSDebuggerInfo *>(ptr);
  auto *ctx = info->ctx;
  if (ctx->gc_enable) return;
  lepus_free(ctx, ptr);
  return;
}

void SetJSDebuggerName(LEPUSContext *ctx, const char *name) {
  auto *info = ctx->debugger_info;
  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, info->debugger_name);
  }
  LEPUS_HeapObjStore(ctx, &info->debugger_name, LEPUS_NewString(ctx, name));
  return;
}

#endif  // ENABLE_QUICKJS_DEBUGGER
