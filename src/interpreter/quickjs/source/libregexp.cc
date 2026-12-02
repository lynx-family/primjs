/*
 * Regular Expression Engine
 *
 * Copyright (c) 2017-2018 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.
#ifdef __cplusplus
extern "C" {
#endif
#include "quickjs/include/libregexp.h"

#include "quickjs/include/cutils.h"
#ifdef __cplusplus
}
#endif

#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quickjs/include/bignum.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wconversion"

/*
  TODO:

  - Add a lock step execution mode (=linear time execution guaranteed)
    when the regular expression is "simple" i.e. no backreference nor
    complicated lookahead. The opcodes are designed for this execution
    model.
*/
#if defined(TEST)
#define DUMP_REOP
#endif

typedef enum {
#define DEF(id, size) REOP_##id,
#include "quickjs/include/libregexp-opcode.h"
#undef DEF
  REOP_COUNT,
} REOPCodeEnum;

#define CAPTURE_COUNT_MAX 255
#define STACK_SIZE_MAX 255

/* unicode code points */
#define CP_LS 0x2028
#define CP_PS 0x2029

#define TMP_BUF_SIZE 128

typedef struct {
  DynBuf byte_code;
  const uint8_t *buf_ptr;
  const uint8_t *buf_end;
  const uint8_t *buf_start;
  int re_flags;
  BOOL is_utf16;
  BOOL unicode_sets;
  BOOL ignore_case;
  BOOL dotall;
  int capture_count;
  int total_capture_count; /* -1 = not computed yet */
  int has_named_captures;  /* -1 = don't know, 0 = no, 1 = yes */
  void *mem_opaque;
  DynBuf group_names;
  union {
    char error_msg[TMP_BUF_SIZE];
    char tmp_buf[TMP_BUF_SIZE];
  } u;
} REParseState;

typedef struct {
#ifdef DUMP_REOP
  const char *name;
#endif
  uint8_t size;
} REOpCode;

static const REOpCode reopcode_info[REOP_COUNT] = {
#ifdef DUMP_REOP
#define DEF(id, size) {#id, size},
#else
#define DEF(id, size) {size},
#endif
#include "quickjs/include/libregexp-opcode.h"
#undef DEF
};

#define RE_HEADER_FLAGS 0
#define RE_HEADER_CAPTURE_COUNT 1
#define RE_HEADER_STACK_SIZE 2

#define RE_HEADER_LEN 7

/* insert 'len' bytes at position 'pos'. Return < 0 if error. */
static int dbuf_insert(DynBuf *s, int pos, int len) {
  if (dbuf_realloc(s, s->size + len)) return -1;
  memmove(s->buf + pos + len, s->buf + pos, s->size - pos);
  s->size += len;
  return 0;
}

/* canonicalize with the specific LEPUS regexp rules */
static uint32_t lre_canonicalize(uint32_t c, BOOL is_utf16) {
  uint32_t res[LRE_CC_RES_LEN_MAX];
  int len;
  if (is_utf16) {
    if (likely(c < 128)) {
      if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
    } else {
      lre_case_conv(res, c, 2);
      c = res[0];
    }
  } else {
    if (likely(c < 128)) {
      if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
    } else {
      /* legacy regexp: to upper case if single char >= 128 */
      len = lre_case_conv(res, c, FALSE);
      if (len == 1 && res[0] >= 128) c = res[0];
    }
  }
  return c;
}

static const uint16_t char_range_d[] = {
    1,
    0x0030,
    0x0039 + 1,
};

/* code point ranges for Zs,Zl or Zp property */
static const uint16_t char_range_s[] = {
    10,
    0x0009,
    0x000D + 1,
    0x0020,
    0x0020 + 1,
    0x00A0,
    0x00A0 + 1,
    0x1680,
    0x1680 + 1,
    0x2000,
    0x200A + 1,
    /* 2028;LINE SEPARATOR;Zl;0;WS;;;;;N;;;;; */
    /* 2029;PARAGRAPH SEPARATOR;Zp;0;B;;;;;N;;;;; */
    0x2028,
    0x2029 + 1,
    0x202F,
    0x202F + 1,
    0x205F,
    0x205F + 1,
    0x3000,
    0x3000 + 1,
    /* FEFF;ZERO WIDTH NO-BREAK SPACE;Cf;0;BN;;;;;N;BYTE ORDER MARK;;;; */
    0xFEFF,
    0xFEFF + 1,
};

static void *lre_realloc_addjudge(__attribute__((unused)) void *opaque,
                                  void *ptr, size_t size,
                                  __attribute__((unused)) int alloc_tag = 0) {
  if (size == 0) {
    free(ptr);
    return NULL;
  }
  return realloc(ptr, size);
}

BOOL lre_is_space(int c) {
  int i, n, low, high;
  n = (countof(char_range_s) - 1) / 2;
  for (i = 0; i < n; i++) {
    low = char_range_s[2 * i + 1];
    if (c < low) return FALSE;
    high = char_range_s[2 * i + 2];
    if (c < high) return TRUE;
  }
  return FALSE;
}

uint32_t const lre_id_start_table_ascii[4] = {
    /* $ A-Z _ a-z */
    0x00000000, 0x00000010, 0x87FFFFFE, 0x07FFFFFE};

uint32_t const lre_id_continue_table_ascii[4] = {
    /* $ 0-9 A-Z _ a-z */
    0x00000000, 0x03FF0010, 0x87FFFFFE, 0x07FFFFFE};

static const uint16_t char_range_w[] = {
    4,      0x0030,     0x0039 + 1, 0x0041,     0x005A + 1,
    0x005F, 0x005F + 1, 0x0061,     0x007A + 1,
};

#define CLASS_RANGE_BASE 0x40000000

typedef enum {
  CHAR_RANGE_d,
  CHAR_RANGE_D,
  CHAR_RANGE_s,
  CHAR_RANGE_S,
  CHAR_RANGE_w,
  CHAR_RANGE_W,
} CharRangeEnum;

static const uint16_t *char_range_table[] = {
    char_range_d,
    char_range_s,
    char_range_w,
};

static int cr_init_char_range(REParseState *s, CharRange *cr, uint32_t c) {
  BOOL invert;
  const uint16_t *c_pt;
  int len, i;

  invert = c & 1;
  c_pt = char_range_table[c >> 1];
  len = *c_pt++;
  cr_init(cr, s->mem_opaque, lre_realloc_addjudge);
  for (i = 0; i < len * 2; i++) {
    if (cr_add_point(cr, c_pt[i])) goto fail;
  }
  if (c == CHAR_RANGE_W && s->ignore_case && s->is_utf16) {
    /* these fold to 's' and 'k' */
    if (cr_union_interval(cr, 0x017f, 0x017f)) goto fail;
    if (cr_union_interval(cr, 0x212a, 0x212a)) goto fail;
  }
  if (invert) {
    if (cr_invert(cr)) goto fail;
  }
  return 0;
fail:
  cr_free(cr);
  return -1;
}

#ifdef DUMP_REOP
static __attribute__((unused)) void lre_dump_bytecode(const uint8_t *buf,
                                                      int buf_len) {
  int pos, len, opcode, bc_len, re_flags, i;
  uint32_t val;

  assert(buf_len >= RE_HEADER_LEN);

  re_flags = buf[0];
  bc_len = get_u32(buf + 3);
  assert(bc_len + RE_HEADER_LEN <= buf_len);
  printf("flags: 0x%x capture_count=%d stack_size=%d\n", re_flags, buf[1],
         buf[2]);
  if (re_flags & LRE_FLAG_NAMED_GROUPS) {
    const char *p;
    p = (char *)buf + RE_HEADER_LEN + bc_len;
    printf("named groups: ");
    for (i = 1; i < buf[1]; i++) {
      if (i != 1) printf(",");
      printf("<%s>", p);
      p += strlen(p) + 1;
    }
    printf("\n");
    assert(p == (char *)(buf + buf_len));
  }
  printf("bytecode_len=%d\n", bc_len);

  buf += RE_HEADER_LEN;
  pos = 0;
  while (pos < bc_len) {
    printf("%5u: ", pos);
    opcode = buf[pos];
    len = reopcode_info[opcode].size;
    if (opcode >= REOP_COUNT) {
      printf(" invalid opcode=0x%02x\n", opcode);
      break;
    }
    if ((pos + len) > bc_len) {
      printf(" buffer overflow (opcode=0x%02x)\n", opcode);
      break;
    }
    printf("%s", reopcode_info[opcode].name);
    switch (opcode) {
      case REOP_char:
        val = get_u16(buf + pos + 1);
        if (val >= ' ' && val <= 126)
          printf(" '%c'", val);
        else
          printf(" 0x%04x", val);
        break;
      case REOP_char32:
        val = get_u32(buf + pos + 1);
        if (val >= ' ' && val <= 126)
          printf(" '%c'", val);
        else
          printf(" 0x%08x", val);
        break;
      case REOP_goto:
      case REOP_split_goto_first:
      case REOP_split_next_first:
      case REOP_loop:
      case REOP_lookahead:
      case REOP_negative_lookahead:
      case REOP_bne_char_pos:
        val = get_u32(buf + pos + 1);
        val += (pos + 5);
        printf(" %u", val);
        break;
      case REOP_simple_greedy_quant:
        printf(" %u %u %u %u", get_u32(buf + pos + 1) + (pos + 17),
               get_u32(buf + pos + 1 + 4), get_u32(buf + pos + 1 + 8),
               get_u32(buf + pos + 1 + 12));
        break;
      case REOP_save_start:
      case REOP_save_end:
      case REOP_back_reference:
      case REOP_backward_back_reference:
        printf(" %u", buf[pos + 1]);
        break;
      case REOP_save_reset:
        printf(" %u %u", buf[pos + 1], buf[pos + 2]);
        break;
      case REOP_push_i32:
        val = get_u32(buf + pos + 1);
        printf(" %d", val);
        break;
      case REOP_range: {
        int n, i;
        n = get_u16(buf + pos + 1);
        len += n * 4;
        for (i = 0; i < n * 2; i++) {
          val = get_u16(buf + pos + 3 + i * 2);
          printf(" 0x%04x", val);
        }
      } break;
      case REOP_range32: {
        int n, i;
        n = get_u16(buf + pos + 1);
        len += n * 8;
        for (i = 0; i < n * 2; i++) {
          val = get_u32(buf + pos + 3 + i * 4);
          printf(" 0x%08x", val);
        }
      } break;
      default:
        break;
    }
    printf("\n");
    pos += len;
  }
}
#endif

static void re_emit_op(REParseState *s, int op) {
  dbuf_putc(&s->byte_code, op);
}

/* return the offset of the u32 value */
static int re_emit_op_u32(REParseState *s, int op, uint32_t val) {
  int pos;
  dbuf_putc(&s->byte_code, op);
  pos = s->byte_code.size;
  dbuf_put_u32(&s->byte_code, val);
  return pos;
}

static int re_emit_goto(REParseState *s, int op, uint32_t val) {
  int pos;
  dbuf_putc(&s->byte_code, op);
  pos = s->byte_code.size;
  dbuf_put_u32(&s->byte_code, val - (pos + 4));
  return pos;
}

static void re_emit_op_u8(REParseState *s, int op, uint32_t val) {
  dbuf_putc(&s->byte_code, op);
  dbuf_putc(&s->byte_code, val);
}

static void re_emit_op_u16(REParseState *s, int op, uint32_t val) {
  dbuf_putc(&s->byte_code, op);
  dbuf_put_u16(&s->byte_code, val);
}

static int __attribute__((format(printf, 2, 3)))
re_parse_error(REParseState *s, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s->u.error_msg, sizeof(s->u.error_msg), fmt, ap);
  va_end(ap);
  return -1;
}

/* Return -1 in case of overflow */
static int parse_digits(const uint8_t **pp) {
  const uint8_t *p;
  uint64_t v;
  int c;

  p = *pp;
  v = 0;
  for (;;) {
    c = *p;
    if (c < '0' || c > '9') break;
    v = v * 10 + c - '0';
    if (v >= INT32_MAX) return -1;
    p++;
  }
  *pp = p;
  return v;
}

static int re_parse_expect(REParseState *s, const uint8_t **pp, int c) {
  const uint8_t *p;
  p = *pp;
  if (*p != c) return re_parse_error(s, "expecting '%c'", c);
  p++;
  *pp = p;
  return 0;
}

/* Parse an escape sequence, *pp points after the '\':
   allow_utf16 value:
   0 : no UTF-16 escapes allowed
   1 : UTF-16 escapes allowed
   2 : UTF-16 escapes allowed and escapes of surrogate pairs are
   converted to a unicode character (unicode regexp case).

   Return the unicode char and update *pp if recognized,
   return -1 if malformed escape,
   return -2 otherwise. */
int lre_parse_escape(const uint8_t **pp, int allow_utf16) {
  const uint8_t *p;
  uint32_t c;

  p = *pp;
  c = *p++;
  switch (c) {
    case 'b':
      c = '\b';
      break;
    case 'f':
      c = '\f';
      break;
    case 'n':
      c = '\n';
      break;
    case 'r':
      c = '\r';
      break;
    case 't':
      c = '\t';
      break;
    case 'v':
      c = '\v';
      break;
    case 'x': {
      /* exactly two hexadecimal digits: "\x{N}" is not valid */
      int h0, h1;

      h0 = from_hex(*p++);
      if (h0 < 0) return -1;
      h1 = from_hex(*p++);
      if (h1 < 0) return -1;
      c = (h0 << 4) | h1;
    } break;
    case 'u': {
      int h, i;
      uint32_t c1;

      if (*p == '{' && allow_utf16) {
        p++;
        c = 0;
        for (;;) {
          h = from_hex(*p++);
          if (h < 0) return -1;
          c = (c << 4) | h;
          if (c > 0x10FFFF) return -1;
          if (*p == '}') break;
        }
        p++;
      } else {
        c = 0;
        for (i = 0; i < 4; i++) {
          h = from_hex(*p++);
          if (h < 0) {
            return -1;
          }
          c = (c << 4) | h;
        }
        if (c >= 0xd800 && c < 0xdc00 && allow_utf16 == 2 && p[0] == '\\' &&
            p[1] == 'u') {
          /* convert an escaped surrogate pair into a
             unicode char */
          c1 = 0;
          for (i = 0; i < 4; i++) {
            h = from_hex(p[2 + i]);
            if (h < 0) break;
            c1 = (c1 << 4) | h;
          }
          if (i == 4 && c1 >= 0xdc00 && c1 < 0xe000) {
            p += 6;
            c = (((c & 0x3ff) << 10) | (c1 & 0x3ff)) + 0x10000;
          }
        }
      }
    } break;
    case '0' ... '7':
      c -= '0';
      if (allow_utf16 == 2) {
        /* only accept \0 not followed by digit */
        if (c != 0 || is_digit(*p)) return -1;
      } else {
        /* parse a legacy octal sequence */
        uint32_t v;
        v = *p - '0';
        if (v > 7) break;
        c = (c << 3) | v;
        p++;
        if (c >= 32) break;
        v = *p - '0';
        if (v > 7) break;
        c = (c << 3) | v;
        p++;
      }
      break;
    default:
      return -2;
  }
  *pp = p;
  return c;
}

#ifdef CONFIG_ALL_UNICODE
/* XXX: we use the same chars for name and value */
static BOOL is_unicode_char(int c) {
  return ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
          (c >= 'a' && c <= 'z') || (c == '_'));
}

static int parse_unicode_property(REParseState *s, CharRange *cr,
                                  const uint8_t **pp, BOOL is_inv) {
  const uint8_t *p;
  char name[64], value[64];
  char *q;
  BOOL script_ext;
  int ret;

  p = *pp;
  if (*p != '{') return re_parse_error(s, "expecting '{' after \\p");
  p++;
  q = name;
  while (is_unicode_char(*p)) {
    if ((q - name) > sizeof(name) - 1) goto unknown_property_name;
    *q++ = *p++;
  }
  *q = '\0';
  q = value;
  if (*p == '=') {
    p++;
    while (is_unicode_char(*p)) {
      if ((q - value) > sizeof(value) - 1)
        return re_parse_error(s, "unknown unicode property value");
      *q++ = *p++;
    }
  }
  *q = '\0';
  if (*p != '}') return re_parse_error(s, "expecting '}'");
  p++;
  //    printf("name=%s value=%s\n", name, value);

  if (!strcmp(name, "Script") || !strcmp(name, "sc")) {
    script_ext = FALSE;
    goto do_script;
  } else if (!strcmp(name, "Script_Extensions") || !strcmp(name, "scx")) {
    script_ext = TRUE;
  do_script:
    cr_init(cr, s->mem_opaque, lre_realloc_addjudge);

    ret = unicode_script(cr, value, script_ext);
    if (ret) {
      cr_free(cr);
      if (ret == -2)
        return re_parse_error(s, "unknown unicode script");
      else
        goto out_of_memory;
    }
  } else if (!strcmp(name, "General_Category") || !strcmp(name, "gc")) {
    cr_init(cr, s->mem_opaque, lre_realloc_addjudge);

    ret = unicode_general_category(cr, value);
    if (ret) {
      cr_free(cr);
      if (ret == -2)
        return re_parse_error(s, "unknown unicode general category");
      else
        goto out_of_memory;
    }
  } else if (value[0] == '\0') {
    cr_init(cr, s->mem_opaque, lre_realloc_addjudge);
    ret = unicode_general_category(cr, name);
    if (ret == -1) {
      cr_free(cr);
      goto out_of_memory;
    }
    if (ret < 0) {
      ret = unicode_prop(cr, name);
      if (ret) {
        cr_free(cr);
        if (ret == -2)
          goto unknown_property_name;
        else
          goto out_of_memory;
      }
    }
  } else {
  unknown_property_name:
    return re_parse_error(s, "unknown unicode property name");
  }

  /* In unicode sets mode \P{...} is the complement of the case folded
     property, so fold first. Unicode mode folds the complement. */
  if (s->ignore_case && s->unicode_sets) {
    if (cr_regexp_canonicalize(cr, s->is_utf16)) {
      cr_free(cr);
      goto out_of_memory;
    }
  }
  if (is_inv) {
    if (cr_invert(cr)) {
      cr_free(cr);
      return -1;
    }
  }
  if (s->ignore_case && !s->unicode_sets) {
    if (cr_regexp_canonicalize(cr, s->is_utf16)) {
      cr_free(cr);
      goto out_of_memory;
    }
  }
  *pp = p;
  return 0;
out_of_memory:
  return re_parse_error(s, "out of memory");
}
#endif /* CONFIG_ALL_UNICODE */

/* return -1 if error otherwise the character or a class range
   (CLASS_RANGE_BASE). In case of class range, 'cr' is
   initialized. Otherwise, it is ignored. */
static int get_class_atom(REParseState *s, CharRange *cr, const uint8_t **pp,
                          BOOL inclass) {
  const uint8_t *p;
  uint32_t c;
  int ret;

  p = *pp;

  c = *p;
  switch (c) {
    case '\\':
      p++;
      if (p >= s->buf_end) goto unexpected_end;
      c = *p++;
      switch (c) {
        case 'd':
          c = CHAR_RANGE_d;
          goto class_range;
        case 'D':
          c = CHAR_RANGE_D;
          goto class_range;
        case 's':
          c = CHAR_RANGE_s;
          goto class_range;
        case 'S':
          c = CHAR_RANGE_S;
          goto class_range;
        case 'w':
          c = CHAR_RANGE_w;
          goto class_range;
        case 'W':
          c = CHAR_RANGE_W;
        class_range:
          if (cr_init_char_range(s, cr, c)) return -1;
          c = CLASS_RANGE_BASE;
          break;
        case 'c':
          c = *p;
          if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (((c >= '0' && c <= '9') || c == '_') && inclass &&
               !s->is_utf16)) { /* Annex B.1.4 */
            c &= 0x1f;
            p++;
          } else if (s->is_utf16) {
            goto invalid_escape;
          } else {
            /* otherwise return '\' and 'c' */
            p--;
            c = '\\';
          }
          break;
        case '-':
          if (s->is_utf16 && !inclass) goto invalid_escape;
          break;
#ifdef CONFIG_ALL_UNICODE
        case 'p':
        case 'P':
          if (s->is_utf16) {
            if (parse_unicode_property(s, cr, &p, (c == 'P'))) return -1;
            c = CLASS_RANGE_BASE;
            break;
          }
          /* fall thru */
#endif
        default:
          p--;
          ret = lre_parse_escape(&p, s->is_utf16 * 2);
          if (ret >= 0) {
            c = ret;
          } else {
            if (ret == -2 && *p != '\0' && strchr("^$\\.*+?()[]{}|/", *p)) {
              /* always valid to escape these characters */
              goto normal_char;
            } else if (s->is_utf16) {
            invalid_escape:
              return re_parse_error(
                  s, "invalid escape sequence in regular expression");
            } else {
              /* just ignore the '\' */
              goto normal_char;
            }
          }
          break;
      }
      break;
    case '\0':
      if (p >= s->buf_end) {
      unexpected_end:
        return re_parse_error(s, "unexpected end");
      }
      /* fall thru */
    default:
    normal_char:
      /* normal char */
      if (c >= 128) {
        c = unicode_from_utf8(p, UTF8_CHAR_LEN_MAX, &p);
        if ((unsigned)c > 0xffff && !s->is_utf16) {
          /* XXX: should handle non BMP-1 code points */
          return re_parse_error(s, "malformed unicode char");
        }
      } else {
        p++;
      }
      break;
  }
  *pp = p;
  return c;
}

static int re_emit_range(REParseState *s, const CharRange *cr) {
  int len, i;
  uint32_t high;

  len = (unsigned)cr->len / 2;
  if (len >= 65535) return re_parse_error(s, "too many ranges");
  if (len == 0) {
    /* not sure it can really happen. Emit a match that is always
       false */
    re_emit_op_u32(s, REOP_char32, -1);
  } else {
    high = cr->points[cr->len - 1];
    if (high == UINT32_MAX) high = cr->points[cr->len - 2];
    if (high <= 0xffff) {
      /* can use 16 bit ranges with the conversion that 0xffff =
         infinity */
      re_emit_op_u16(s, REOP_range, len);
      for (i = 0; i < cr->len; i += 2) {
        dbuf_put_u16(&s->byte_code, cr->points[i]);
        high = cr->points[i + 1] - 1;
        if (high == UINT32_MAX - 1) high = 0xffff;
        dbuf_put_u16(&s->byte_code, high);
      }
    } else {
      re_emit_op_u16(s, REOP_range32, len);
      for (i = 0; i < cr->len; i += 2) {
        dbuf_put_u32(&s->byte_code, cr->points[i]);
        dbuf_put_u32(&s->byte_code, cr->points[i + 1] - 1);
      }
    }
  }
  return 0;
}

static int re_parse_char_class(REParseState *s, const uint8_t **pp) {
  const uint8_t *p;
  uint32_t c1, c2;
  CharRange cr_s, *cr = &cr_s;
  CharRange cr1_s, *cr1 = &cr1_s;
  BOOL invert;

  cr_init(cr, s->mem_opaque, lre_realloc_addjudge);
  p = *pp;
  p++; /* skip '[' */
  invert = FALSE;
  if (*p == '^') {
    p++;
    invert = TRUE;
  }
  for (;;) {
    if (*p == ']') break;
    c1 = get_class_atom(s, cr1, &p, TRUE);
    if ((int)c1 < 0) goto fail;
    if (*p == '-' && p[1] != ']') {
      const uint8_t *p0 = p + 1;
      if (c1 >= CLASS_RANGE_BASE) {
        if (s->is_utf16) {
          cr_free(cr1);
          goto invalid_class_range;
        }
        /* Annex B: match '-' character */
        goto class_atom;
      }
      c2 = get_class_atom(s, cr1, &p0, TRUE);
      if ((int)c2 < 0) goto fail;
      if (c2 >= CLASS_RANGE_BASE) {
        cr_free(cr1);
        if (s->is_utf16) {
          goto invalid_class_range;
        }
        /* Annex B: match '-' character */
        goto class_atom;
      }
      p = p0;
      if (c2 < c1) {
      invalid_class_range:
        re_parse_error(s, "invalid class range");
        goto fail;
      }
      if (cr_union_interval(cr, c1, c2)) goto memory_error;
    } else {
    class_atom:
      if (c1 >= CLASS_RANGE_BASE) {
        int ret;
        ret = cr_union1(cr, cr1->points, cr1->len);
        cr_free(cr1);
        if (ret) goto memory_error;
      } else {
        if (cr_union_interval(cr, c1, c1)) goto memory_error;
      }
    }
  }
  if (s->ignore_case) {
    if (cr_regexp_canonicalize(cr, s->is_utf16)) goto memory_error;
  }
  if (invert) {
    if (cr_invert(cr)) goto memory_error;
  }
  if (re_emit_range(s, cr)) goto fail;
  cr_free(cr);
  p++; /* skip ']' */
  *pp = p;
  return 0;
memory_error:
  re_parse_error(s, "out of memory");
fail:
  cr_free(cr);
  return -1;
}

/* Character classes in unicode sets mode (the 'v' flag). */

/* A class set holds code points and strings that are empty or longer than
   one code point. A string is stored as its length then its code points. */
typedef struct {
  CharRange cr;
  DynBuf strings;
  int string_count;
} REClassSet;

#define RE_CLASS_SET_DEPTH_MAX 64

static int re_parse_nested_class(REParseState *s, REClassSet *set,
                                 const uint8_t **pp, int depth);

static void re_class_set_init(REParseState *s, REClassSet *set) {
  cr_init(&set->cr, s->mem_opaque, lre_realloc_addjudge);
  dbuf_init2(&set->strings, s->mem_opaque, lre_realloc_addjudge);
  set->string_count = 0;
}

static void re_class_set_free(REClassSet *set) {
  cr_free(&set->cr);
  dbuf_free(&set->strings);
}

static BOOL re_class_set_has_string(const REClassSet *set, const uint32_t *str,
                                    uint32_t len) {
  const uint32_t *q = (const uint32_t *)set->strings.buf;
  int i;
  for (i = 0; i < set->string_count; i++) {
    if (q[0] == len && (len == 0 || !memcmp(q + 1, str, len * sizeof(*q))))
      return TRUE;
    q += 1 + q[0];
  }
  return FALSE;
}

static int re_class_set_add_string(REClassSet *set, const uint32_t *str,
                                   uint32_t len) {
  if (re_class_set_has_string(set, str, len)) return 0;
  if (dbuf_put(&set->strings, (const uint8_t *)&len, sizeof(len))) return -1;
  if (len != 0 &&
      dbuf_put(&set->strings, (const uint8_t *)str, len * sizeof(*str)))
    return -1;
  set->string_count++;
  return 0;
}

/* a = a op b, where op is '|', '&' or '-' */
static int re_class_set_op(REParseState *s, REClassSet *a, const REClassSet *b,
                           int op) {
  CharRange cr, inv;
  DynBuf kept;
  const uint32_t *q;
  int i, ret, kept_count;

  cr_init(&cr, s->mem_opaque, lre_realloc_addjudge);
  if (op == '-') {
    cr_init(&inv, s->mem_opaque, lre_realloc_addjudge);
    ret = cr_copy(&inv, &b->cr);
    if (!ret) ret = cr_invert(&inv);
    if (!ret)
      ret =
          cr_op(&cr, a->cr.points, a->cr.len, inv.points, inv.len, CR_OP_INTER);
    cr_free(&inv);
  } else {
    ret = cr_op(&cr, a->cr.points, a->cr.len, b->cr.points, b->cr.len,
                op == '|' ? CR_OP_UNION : CR_OP_INTER);
  }
  if (ret) {
    cr_free(&cr);
    return -1;
  }
  cr_free(&a->cr);
  a->cr = cr;

  if (op == '|') {
    q = (const uint32_t *)b->strings.buf;
    for (i = 0; i < b->string_count; i++) {
      if (re_class_set_add_string(a, q + 1, q[0])) return -1;
      q += 1 + q[0];
    }
    return 0;
  }
  /* keep the strings of a that b has for '&' and that b lacks for '-' */
  dbuf_init2(&kept, s->mem_opaque, lre_realloc_addjudge);
  kept_count = 0;
  q = (const uint32_t *)a->strings.buf;
  for (i = 0; i < a->string_count; i++) {
    if (re_class_set_has_string(b, q + 1, q[0]) == (op == '&')) {
      if (dbuf_put(&kept, (const uint8_t *)q, (1 + q[0]) * sizeof(*q))) {
        dbuf_free(&kept);
        return -1;
      }
      kept_count++;
    }
    q += 1 + q[0];
  }
  dbuf_free(&a->strings);
  a->strings = kept;
  a->string_count = kept_count;
  return 0;
}

/* ClassSetCharacter or a class escape. Returns the code point,
   CLASS_RANGE_BASE if a class escape filled cr, or -1 on error. */
static int re_parse_class_set_char(REParseState *s, CharRange *cr,
                                   const uint8_t **pp) {
  const uint8_t *p = *pp;
  int c;

  if (p >= s->buf_end) return re_parse_error(s, "unexpected end");
  c = *p;
  if (c == '\\') {
    if (p[1] != '\0' && strchr("&-!#%,:;<=>@`~", p[1])) {
      *pp = p + 2;
      return p[1];
    }
    return get_class_atom(s, cr, pp, TRUE);
  }
  /* strchr() also finds the terminating NUL: a literal U+0000 is valid */
  if (c != 0 && strchr("()[]{}/-|", c))
    return re_parse_error(s, "invalid character in a class set");
  if (c != 0 && strchr("&!#$%*+,.:;<=>?@^`~", c) && p[1] == c)
    return re_parse_error(s, "invalid operator in a class set");
  return get_class_atom(s, cr, pp, TRUE);
}

/* \q{...}: alternatives of several code points become strings and the
   others code points */
static int re_parse_class_string_disjunction(REParseState *s, REClassSet *set,
                                             const uint8_t **pp) {
  const uint8_t *p = *pp + 3; /* skip '\q{' */
  CharRange unused;
  DynBuf str;
  uint32_t count, c32;
  int c, ret = -1;

  dbuf_init2(&str, s->mem_opaque, lre_realloc_addjudge);
  for (;;) {
    str.size = 0;
    count = 0;
    while (*p != '|' && *p != '}') {
      cr_init(&unused, s->mem_opaque, lre_realloc_addjudge);
      c = re_parse_class_set_char(s, &unused, &p);
      cr_free(&unused);
      if (c < 0) goto done;
      if (c >= CLASS_RANGE_BASE) {
        re_parse_error(s, "invalid character in a class string");
        goto done;
      }
      c32 = s->ignore_case ? lre_canonicalize(c, TRUE) : (uint32_t)c;
      if (dbuf_put(&str, (const uint8_t *)&c32, sizeof(c32))) goto memory_error;
      count++;
    }
    if (count == 1) {
      c32 = *(const uint32_t *)str.buf;
      if (cr_union_interval(&set->cr, c32, c32)) goto memory_error;
    } else if (re_class_set_add_string(set, (const uint32_t *)str.buf, count)) {
      goto memory_error;
    }
    if (*p == '}') break;
    p++;
  }
  *pp = p + 1;
  ret = 0;
  goto done;
memory_error:
  re_parse_error(s, "out of memory");
done:
  dbuf_free(&str);
  return ret;
}

/* One item of a class set: a nested class, a class string disjunction, a
   class escape, a character or, when allowed, a range of characters. */
static int re_parse_class_set_item(REParseState *s, REClassSet *set,
                                   const uint8_t **pp, BOOL allow_range,
                                   BOOL *pis_range, int depth) {
  const uint8_t *p = *pp;
  CharRange unused;
  int c1, c2;

  *pis_range = FALSE;
  if (*p == '[') {
    if (re_parse_nested_class(s, set, &p, depth)) return -1;
  } else if (p[0] == '\\' && p[1] == 'q' && p[2] == '{') {
    if (re_parse_class_string_disjunction(s, set, &p)) return -1;
  } else {
    c1 = re_parse_class_set_char(s, &set->cr, &p);
    if (c1 < 0) return -1;
    if (c1 < CLASS_RANGE_BASE) {
      c2 = c1;
      if (allow_range && p[0] == '-' && p[1] != '-') {
        p++;
        cr_init(&unused, s->mem_opaque, lre_realloc_addjudge);
        c2 = re_parse_class_set_char(s, &unused, &p);
        cr_free(&unused);
        if (c2 < 0) return -1;
        if (c2 >= CLASS_RANGE_BASE || c2 < c1)
          return re_parse_error(s, "invalid class range");
        *pis_range = TRUE;
      }
      if (cr_union_interval(&set->cr, c1, c2))
        return re_parse_error(s, "out of memory");
      /* The input is canonicalized when matching, so the set needs the
         canonical form of each of its code points. A class escape is
         already folded: folding the complement \P{...} again would add
         back the canonical forms it excludes. */
      if (s->ignore_case && cr_regexp_canonicalize(&set->cr, TRUE))
        return re_parse_error(s, "out of memory");
    }
  }
  *pp = p;
  return 0;
}

/* ClassSetExpression: a union, an intersection or a subtraction, up to the
   closing ']', which is left to the caller */
static int re_parse_class_set_expr(REParseState *s, REClassSet *set,
                                   const uint8_t **pp, int depth) {
  const uint8_t *p = *pp;
  REClassSet operand;
  BOOL is_range, first = TRUE;
  int op = 0, next_op, ret;

  for (;;) {
    if (p >= s->buf_end) return re_parse_error(s, "unexpected end");
    if (*p == ']') break;
    next_op = '|';
    if (!first) {
      if (p[0] == '&' && p[1] == '&') {
        next_op = '&';
        p += 2;
        if (*p == '&') goto invalid_operation;
      } else if (p[0] == '-' && p[1] == '-') {
        next_op = '-';
        p += 2;
      }
      /* operators cannot be mixed, and only a union has ranges */
      if (op != 0 && op != next_op) goto invalid_operation;
      op = next_op;
    }
    re_class_set_init(s, &operand);
    if (re_parse_class_set_item(s, &operand, &p, next_op == '|', &is_range,
                                depth)) {
      re_class_set_free(&operand);
      return -1;
    }
    if (is_range) op = '|';
    ret = re_class_set_op(s, set, &operand, next_op);
    re_class_set_free(&operand);
    if (ret) return re_parse_error(s, "out of memory");
    first = FALSE;
  }
  *pp = p;
  return 0;
invalid_operation:
  return re_parse_error(s, "invalid operation in a class set");
}

/* a class in unicode sets mode, from its '[' to its ']' */
static int re_parse_nested_class(REParseState *s, REClassSet *set,
                                 const uint8_t **pp, int depth) {
  const uint8_t *p = *pp;
  BOOL invert = FALSE;

  if (depth > RE_CLASS_SET_DEPTH_MAX)
    return re_parse_error(s, "too many nested classes");
  p++; /* skip '[' */
  if (*p == '^') {
    p++;
    invert = TRUE;
  }
  if (re_parse_class_set_expr(s, set, &p, depth + 1)) return -1;
  p++; /* skip ']' */
  if (invert) {
    /* XXX: the spec makes this an early error whenever the class may
       contain strings (MayContainStrings), e.g. [^[\q{ab}--\q{ab}]] too;
       only the strings left after the set operations are checked. */
    if (set->string_count != 0)
      return re_parse_error(s, "negated class may contain strings");
    if (cr_invert(&set->cr)) return re_parse_error(s, "out of memory");
  }
  *pp = p;
  return 0;
}

static void re_emit_class_set_char(REParseState *s, uint32_t c,
                                   BOOL is_backward_dir) {
  if (is_backward_dir) re_emit_op(s, REOP_prev);
  if (c <= 0xffff)
    re_emit_op_u16(s, REOP_char, c);
  else
    re_emit_op_u32(s, REOP_char32, c);
  if (is_backward_dir) re_emit_op(s, REOP_prev);
}

/* an alternative of a class: every one but the last starts with a split */
static int re_class_set_alternative_start(REParseState *s, int *premaining) {
  if (--*premaining > 0) return re_emit_op_u32(s, REOP_split_next_first, 0);
  return -1;
}

static void re_class_set_alternative_end(REParseState *s, int split_pos,
                                         int *plast_goto) {
  if (split_pos < 0) return;
  /* the pending gotos are chained through their operands */
  *plast_goto = re_emit_op_u32(s, REOP_goto, *plast_goto);
  put_u32(s->byte_code.buf + split_pos, s->byte_code.size - (split_pos + 4));
}

/* Parse and emit a class in unicode sets mode. Its strings are tried
   longest first, then its code points, then the empty string. */
static int re_parse_class_set_term(REParseState *s, const uint8_t **pp,
                                   BOOL is_backward_dir) {
  REClassSet set;
  const uint32_t *q;
  uint32_t len, max_len;
  int i, j, remaining, last_goto, split_pos, pos;
  BOOL has_empty, has_range;

  re_class_set_init(s, &set);
  if (re_parse_nested_class(s, &set, pp, 0)) goto fail;

  max_len = 0;
  has_empty = FALSE;
  q = (const uint32_t *)set.strings.buf;
  for (i = 0; i < set.string_count; i++) {
    if (q[0] == 0)
      has_empty = TRUE;
    else if (q[0] > max_len)
      max_len = q[0];
    q += 1 + q[0];
  }
  /* a set without strings emits its range even when it is empty */
  has_range = set.cr.len != 0 || set.string_count == 0;
  remaining = set.string_count + has_range;
  last_goto = -1;

  for (len = max_len; len >= 2; len--) {
    q = (const uint32_t *)set.strings.buf;
    for (i = 0; i < set.string_count; i++) {
      if (q[0] == len) {
        split_pos = re_class_set_alternative_start(s, &remaining);
        for (j = 0; j < (int)len; j++) {
          re_emit_class_set_char(
              s, q[1 + (is_backward_dir ? (int)len - 1 - j : j)],
              is_backward_dir);
        }
        re_class_set_alternative_end(s, split_pos, &last_goto);
      }
      q += 1 + q[0];
    }
  }
  if (has_range) {
    split_pos = re_class_set_alternative_start(s, &remaining);
    if (is_backward_dir) re_emit_op(s, REOP_prev);
    if (re_emit_range(s, &set.cr)) goto fail;
    if (is_backward_dir) re_emit_op(s, REOP_prev);
    re_class_set_alternative_end(s, split_pos, &last_goto);
  }
  /* the empty string, when present, is the last alternative and emits
     nothing */
  while (last_goto >= 0) {
    pos = get_u32(s->byte_code.buf + last_goto);
    put_u32(s->byte_code.buf + last_goto, s->byte_code.size - (last_goto + 4));
    last_goto = pos;
  }
  re_class_set_free(&set);
  return 0;
fail:
  re_class_set_free(&set);
  return -1;
}

/* Return FALSE if the opcodes in bc_buf[] always advance the character
   pointer. *pneed_capture_init is set to FALSE if they always set all their
   captures and do not depend on the previous value of a capture. */
static BOOL re_need_check_adv_and_capture_init(BOOL *pneed_capture_init,
                                               const uint8_t *bc_buf,
                                               int bc_buf_len) {
  int pos, opcode, len;
  uint32_t val;
  BOOL need_check_adv, need_capture_init;

  need_check_adv = TRUE;
  need_capture_init = FALSE;
  pos = 0;
  while (pos < bc_buf_len) {
    opcode = bc_buf[pos];
    len = reopcode_info[opcode].size;
    switch (opcode) {
      case REOP_range:
        val = get_u16(bc_buf + pos + 1);
        len += val * 4;
        need_check_adv = FALSE;
        break;
      case REOP_range32:
        val = get_u16(bc_buf + pos + 1);
        len += val * 8;
        need_check_adv = FALSE;
        break;
      case REOP_char:
      case REOP_char32:
      case REOP_dot:
      case REOP_any:
        need_check_adv = FALSE;
        break;
      case REOP_simple_greedy_quant:
        /* skip the atom: it has no capture */
        len += get_u32(bc_buf + pos + 1);
        if (get_u32(bc_buf + pos + 1 + 4) > 0) need_check_adv = FALSE;
        break;
      case REOP_line_start:
      case REOP_line_end:
      case REOP_push_i32:
      case REOP_push_char_pos:
      case REOP_drop:
      case REOP_word_boundary:
      case REOP_not_word_boundary:
      case REOP_prev:
      case REOP_save_start:
      case REOP_save_end:
      case REOP_save_reset:
        /* no effect */
        break;
      case REOP_back_reference:
      case REOP_backward_back_reference:
        need_capture_init = TRUE;
        break;
      default:
        /* safe behavior: we cannot predict the outcome */
        need_capture_init = TRUE;
        goto done;
    }
    pos += len;
  }
done:
  *pneed_capture_init = need_capture_init;
  return need_check_adv;
}

/* return -1 if a simple quantifier cannot be used. Otherwise return
   the number of characters in the atom. */
static int re_is_simple_quantifier(const uint8_t *bc_buf, int bc_buf_len) {
  int pos, opcode, len, count;
  uint32_t val;

  count = 0;
  pos = 0;
  while (pos < bc_buf_len) {
    opcode = bc_buf[pos];
    len = reopcode_info[opcode].size;
    switch (opcode) {
      case REOP_range:
        val = get_u16(bc_buf + pos + 1);
        len += val * 4;
        goto simple_char;
      case REOP_range32:
        val = get_u16(bc_buf + pos + 1);
        len += val * 8;
        goto simple_char;
      case REOP_char:
      case REOP_char32:
      case REOP_dot:
      case REOP_any:
      simple_char:
        count++;
        break;
      case REOP_line_start:
      case REOP_line_end:
      case REOP_word_boundary:
      case REOP_not_word_boundary:
        break;
      default:
        return -1;
    }
    pos += len;
  }
  return count;
}

/* '*pp' is the first char after '<' */
static int re_parse_group_name(char *buf, int buf_size, const uint8_t **pp) {
  const uint8_t *p, *p1;
  uint32_t c, d;
  char *q;

  p = *pp;
  q = buf;
  for (;;) {
    c = *p;
    if (c == '\\') {
      p++;
      if (*p != 'u') return -1;
      /* a group name accepts the code point form and escaped surrogate
         pairs whatever the flags */
      c = lre_parse_escape(&p, 2);
    } else if (c == '>') {
      break;
    } else if (c >= 128) {
      c = unicode_from_utf8(p, UTF8_CHAR_LEN_MAX, &p);
      /* without the u flag the pattern is CESU-8: join a surrogate pair */
      if (c >= 0xD800 && c <= 0xDBFF) {
        d = unicode_from_utf8(p, UTF8_CHAR_LEN_MAX, &p1);
        if (d >= 0xDC00 && d <= 0xDFFF) {
          c = 0x10000 + 0x400 * (c - 0xD800) + (d - 0xDC00);
          p = p1;
        }
      }
    } else {
      p++;
    }
    if (c > 0x10FFFF) return -1;
    if (q == buf) {
      if (!lre_js_is_ident_first(c)) return -1;
    } else {
      if (!lre_js_is_ident_next(c)) return -1;
    }
    if ((q - buf + UTF8_CHAR_LEN_MAX + 1) > buf_size) return -1;
    if (c < 128) {
      *q++ = c;
    } else {
      q += unicode_to_utf8((uint8_t *)q, c);
    }
  }
  if (q == buf) return -1;
  *q = '\0';
  p++;
  *pp = p;
  return 0;
}

/* if capture_name = NULL: return the number of captures + 1.
   Otherwise, return the capture index corresponding to capture_name
   or -1 if none */
static int re_parse_captures(REParseState *s, int *phas_named_captures,
                             const char *capture_name) {
  const uint8_t *p;
  int capture_index;
  char name[TMP_BUF_SIZE];

  capture_index = 1;
  *phas_named_captures = 0;
  for (p = s->buf_start; p < s->buf_end; p++) {
    switch (*p) {
      case '(':
        if (p[1] == '?') {
          if (p[2] == '<' && p[3] != '=' && p[3] != '!') {
            *phas_named_captures = 1;
            /* potential named capture */
            if (capture_name) {
              p += 3;
              if (re_parse_group_name(name, sizeof(name), &p) == 0) {
                if (!strcmp(name, capture_name)) return capture_index;
              }
            }
            capture_index++;
          }
        } else {
          capture_index++;
        }
        break;
      case '\\':
        p++;
        break;
      case '[':
        for (p += 1 + (*p == ']'); p < s->buf_end && *p != ']'; p++) {
          if (*p == '\\') p++;
        }
        break;
    }
  }
  if (capture_name)
    return -1;
  else
    return capture_index;
}

static int re_count_captures(REParseState *s) {
  if (s->total_capture_count < 0) {
    s->total_capture_count = re_parse_captures(s, &s->has_named_captures, NULL);
  }
  return s->total_capture_count;
}

static BOOL re_has_named_captures(REParseState *s) {
  if (s->has_named_captures < 0) re_count_captures(s);
  return s->has_named_captures;
}

static int find_group_name(REParseState *s, const char *name) {
  const char *p, *buf_end;
  size_t len, name_len;
  int capture_index;

  name_len = strlen(name);
  p = (char *)s->group_names.buf;
  buf_end = (char *)s->group_names.buf + s->group_names.size;
  capture_index = 1;
  while (p < buf_end) {
    len = strlen(p);
    if (len == name_len && memcmp(name, p, name_len) == 0) return capture_index;
    p += len + 1;
    capture_index++;
  }
  return -1;
}

static int re_parse_disjunction(REParseState *s, BOOL is_backward_dir);
static int parse_digits(const uint8_t **pp, BOOL allow_overflow) {
  const uint8_t *p;
  uint64_t v;
  uint8_t c;

  p = *pp;
  v = 0;
  for (;;) {
    c = *p;
    if (c < '0' || c > '9') break;
    v = v * 10 + c - '0';
    if (v >= INT32_MAX) {
      if (allow_overflow)
        v = INT32_MAX;
      else
        return -1;
    }
    p++;
  }
  *pp = p;
  return v;
}
static int re_parse_term(REParseState *s, BOOL is_backward_dir) {
  const uint8_t *p;
  int c, last_atom_start, quant_min, quant_max, last_capture_count;
  BOOL greedy, is_neg, is_backward_lookahead;
  CharRange cr_s, *cr = &cr_s;

  if (unlikely(lre_check_stack_overflow(s->mem_opaque, 0)))
    return re_parse_error(s, "stack overflow");

  last_atom_start = -1;
  last_capture_count = 0;
  p = s->buf_ptr;
  c = *p;
  const uint8_t *p1 = nullptr;
  switch (c) {
    case '^':
      p++;
      re_emit_op(s, REOP_line_start);
      break;
    case '$':
      p++;
      re_emit_op(s, REOP_line_end);
      break;
    case '.':
      p++;
      last_atom_start = s->byte_code.size;
      last_capture_count = s->capture_count;
      if (is_backward_dir) re_emit_op(s, REOP_prev);
      re_emit_op(s, s->dotall ? REOP_any : REOP_dot);
      if (is_backward_dir) re_emit_op(s, REOP_prev);
      break;
    case '{':
      if (s->is_utf16) {
        return re_parse_error(s, "syntax error");
      } else if (!is_digit(p[1])) {
        /* Annex B: we accept '{' not followed by digits as a
           normal atom */
        goto parse_class_atom;
      } else {
        const uint8_t *p1 = p + 1;
        /* Annex B: error if it is like a repetition count */
        parse_digits(&p1, TRUE);
        if (*p1 == ',') {
          p1++;
          if (is_digit(*p1)) {
            parse_digits(&p1, TRUE);
          }
        }
        if (*p1 != '}') {
          goto parse_class_atom;
        }
      }
      /* fall tru */
    case '*':
    case '+':
    case '?':
      return re_parse_error(s, "nothing to repeat");
    case '(':
      if (p[1] == '?') {
        if (p[2] == ':') {
          p += 3;
          last_atom_start = s->byte_code.size;
          last_capture_count = s->capture_count;
          s->buf_ptr = p;
          if (re_parse_disjunction(s, is_backward_dir)) return -1;
          p = s->buf_ptr;
          if (re_parse_expect(s, &p, ')')) return -1;
        } else if ((p[2] == '=' || p[2] == '!')) {
          is_neg = (p[2] == '!');
          is_backward_lookahead = FALSE;
          p += 3;
          goto lookahead;
        } else if (p[2] == '<' && (p[3] == '=' || p[3] == '!')) {
          int pos;
          is_neg = (p[3] == '!');
          is_backward_lookahead = TRUE;
          p += 4;
          /* lookahead */
        lookahead:
          /* Annex B allows lookahead to be used as an atom for
             the quantifiers */
          if (!s->is_utf16 && !is_backward_lookahead) {
            last_atom_start = s->byte_code.size;
            last_capture_count = s->capture_count;
          }
          pos = re_emit_op_u32(s, REOP_lookahead + is_neg, 0);
          s->buf_ptr = p;
          if (re_parse_disjunction(s, is_backward_lookahead)) return -1;
          p = s->buf_ptr;
          if (re_parse_expect(s, &p, ')')) return -1;
          re_emit_op(s, REOP_match);
          /* jump after the 'match' after the lookahead is successful */
          if (dbuf_error(&s->byte_code)) goto out_of_memory;
          put_u32(s->byte_code.buf + pos, s->byte_code.size - (pos + 4));
        } else if (p[2] == '<') {
          p += 3;
          if (re_parse_group_name(s->u.tmp_buf, sizeof(s->u.tmp_buf), &p)) {
            return re_parse_error(s, "invalid group name");
          }
          if (find_group_name(s, s->u.tmp_buf) > 0) {
            return re_parse_error(s, "duplicate group name");
          }
          /* group name with a trailing zero */
          dbuf_put(&s->group_names, (uint8_t *)s->u.tmp_buf,
                   strlen(s->u.tmp_buf) + 1);
          s->has_named_captures = 1;
          goto parse_capture;
        } else {
          return re_parse_error(s, "invalid group");
        }
      } else {
        int capture_index;
        p++;
        /* capture without group name */
        dbuf_putc(&s->group_names, 0);
      parse_capture:
        if (s->capture_count >= CAPTURE_COUNT_MAX)
          return re_parse_error(s, "too many captures");
        last_atom_start = s->byte_code.size;
        last_capture_count = s->capture_count;
        capture_index = s->capture_count++;
        re_emit_op_u8(s, REOP_save_start + is_backward_dir, capture_index);

        s->buf_ptr = p;
        if (re_parse_disjunction(s, is_backward_dir)) return -1;
        p = s->buf_ptr;

        re_emit_op_u8(s, REOP_save_start + 1 - is_backward_dir, capture_index);

        if (re_parse_expect(s, &p, ')')) return -1;
      }
      break;
    case '\\':
      switch (p[1]) {
        case 'b':
        case 'B':
          re_emit_op(s, REOP_word_boundary + (p[1] != 'b'));
          p += 2;
          break;
        case 'k': {
          const uint8_t *p1;
          int dummy_res;

          p1 = p;
          if (p1[2] != '<') {
            /* annex B: we tolerate invalid group names in non
               unicode mode if there is no named capture
               definition */
            if (s->is_utf16 || re_has_named_captures(s))
              return re_parse_error(s, "expecting group name");
            else
              goto parse_class_atom;
          }
          p1 += 3;
          if (re_parse_group_name(s->u.tmp_buf, sizeof(s->u.tmp_buf), &p1)) {
            if (s->is_utf16 || re_has_named_captures(s))
              return re_parse_error(s, "invalid group name");
            else
              goto parse_class_atom;
          }
          c = find_group_name(s, s->u.tmp_buf);
          if (c < 0) {
            /* no capture name parsed before, try to look
               after (inefficient, but hopefully not common */
            c = re_parse_captures(s, &dummy_res, s->u.tmp_buf);
            if (c < 0) {
              if (s->is_utf16 || re_has_named_captures(s))
                return re_parse_error(s, "group name not defined");
              else
                goto parse_class_atom;
            }
          }
          p = p1;
        }
          goto emit_back_reference;
        case '0':
          p += 2;
          c = 0;
          if (s->is_utf16) {
            if (is_digit(*p)) {
              return re_parse_error(
                  s, "invalid decimal escape in regular expression");
            }
          } else {
            /* Annex B.1.4: accept legacy octal */
            if (*p >= '0' && *p <= '7') {
              c = *p++ - '0';
              if (*p >= '0' && *p <= '7') {
                c = (c << 3) + *p++ - '0';
              }
            }
          }
          goto normal_char;
        case '1' ... '9': {
          const uint8_t *q;
          q = ++p;

          c = parse_digits(&p);
          if (c < 0 || (c >= s->capture_count && c >= re_count_captures(s))) {
            if (!s->is_utf16) {
              /* Annex B.1.4: accept legacy octal */
              p = q;
              if (*p <= '7') {
                c = 0;
                if (*p <= '3') c = *p++ - '0';
                if (*p >= '0' && *p <= '7') {
                  c = (c << 3) + *p++ - '0';
                  if (*p >= '0' && *p <= '7') {
                    c = (c << 3) + *p++ - '0';
                  }
                }
              } else {
                c = *p++;
              }
              goto normal_char;
            }
            return re_parse_error(
                s, "back reference out of range in regular expression");
          }
        emit_back_reference:
          last_atom_start = s->byte_code.size;
          last_capture_count = s->capture_count;
          re_emit_op_u8(s, REOP_back_reference + is_backward_dir, c);
        } break;
        default:
          goto parse_class_atom;
      }
      break;
    case '[':
      last_atom_start = s->byte_code.size;
      last_capture_count = s->capture_count;
      if (s->unicode_sets) {
        if (re_parse_class_set_term(s, &p, is_backward_dir)) return -1;
        break;
      }
      if (is_backward_dir) re_emit_op(s, REOP_prev);
      if (re_parse_char_class(s, &p)) return -1;
      if (is_backward_dir) re_emit_op(s, REOP_prev);
      break;
    case ']':
    case '}':
      if (s->is_utf16) return re_parse_error(s, "syntax error");
      goto parse_class_atom;
    default:
    parse_class_atom:
      c = get_class_atom(s, cr, &p, FALSE);
      if ((int)c < 0) return -1;
    normal_char:
      last_atom_start = s->byte_code.size;
      last_capture_count = s->capture_count;
      if (is_backward_dir) re_emit_op(s, REOP_prev);
      if (c < CLASS_RANGE_BASE && s->ignore_case) {
        c = lre_canonicalize(c, s->is_utf16);
        if (s->is_utf16 && lre_case_fold_pair(c) != c) {
          /* Match both characters. Folding one to the other at execution
             would break the existing bytecode that contains that one. */
          cr_init(cr, s->mem_opaque, lre_realloc_addjudge);
          if (cr_union_interval(cr, c, c) ||
              cr_regexp_canonicalize(cr, s->is_utf16)) {
            cr_free(cr);
            goto out_of_memory;
          }
          c = CLASS_RANGE_BASE;
        }
      }
      if (c >= CLASS_RANGE_BASE) {
        int ret;
        ret = re_emit_range(s, cr);
        cr_free(cr);
        if (ret) return -1;
      } else {
        if (c <= 0xffff)
          re_emit_op_u16(s, REOP_char, c);
        else
          re_emit_op_u32(s, REOP_char32, c);
      }
      if (is_backward_dir) re_emit_op(s, REOP_prev);
      break;
  }

  /* quantifier */
  if (last_atom_start >= 0) {
    c = *p;
    switch (c) {
      case '*':
        p++;
        quant_min = 0;
        quant_max = INT32_MAX;
        goto quantifier;
      case '+':
        p++;
        quant_min = 1;
        quant_max = INT32_MAX;
        goto quantifier;
      case '?':
        p++;
        quant_min = 0;
        quant_max = 1;
        goto quantifier;
      case '{': {
        p1 = p;
        /* As an extension (see ES6 annex B), we accept '{' not
           followed by digits as a normal atom */
        if (!is_digit(p[1])) {
          if (s->is_utf16) goto invalid_quant_count;
          break;
        }
        p++;
        quant_min = parse_digits(&p, TRUE);
        quant_max = quant_min;
        if (*p == ',') {
          p++;
          if (is_digit(*p)) {
            quant_max = parse_digits(&p, TRUE);
            if (quant_max < quant_min) {
            invalid_quant_count: {
              return re_parse_error(s, "invalid repetition count");
            }
            }
          } else {
            quant_max = INT32_MAX; /* infinity */
          }
        }
        if (*p != '}' && !s->is_utf16) {
          /* Annex B: normal atom if invalid '{' syntax */
          p = p1;
          break;
        }
        if (re_parse_expect(s, &p, '}')) {
          return -1;
        }
      }
      quantifier:
        greedy = TRUE;
        if (*p == '?') {
          p++;
          greedy = FALSE;
        }
        if (last_atom_start < 0) {
          return re_parse_error(s, "nothing to repeat");
        }
        /* the last instruction may be incomplete */
        if (dbuf_error(&s->byte_code)) goto out_of_memory;
        if (greedy && quant_max > 0) {
          int len, pos;

          /* specific optimization for simple quantifiers */
          len = re_is_simple_quantifier(s->byte_code.buf + last_atom_start,
                                        s->byte_code.size - last_atom_start);
          if (len > 0) {
            re_emit_op(s, REOP_match);

            if (dbuf_insert(&s->byte_code, last_atom_start, 17))
              goto out_of_memory;
            pos = last_atom_start;
            s->byte_code.buf[pos++] = REOP_simple_greedy_quant;
            put_u32(&s->byte_code.buf[pos],
                    s->byte_code.size - last_atom_start - 17);
            pos += 4;
            put_u32(&s->byte_code.buf[pos], quant_min);
            pos += 4;
            put_u32(&s->byte_code.buf[pos], quant_max);
            pos += 4;
            put_u32(&s->byte_code.buf[pos], len);
            pos += 4;
            goto done;
          }
        }

        {
          BOOL need_check_adv, need_capture_init, has_counter;
          int len, pos, start, loop_start, count;

          need_check_adv = re_need_check_adv_and_capture_init(
              &need_capture_init, s->byte_code.buf + last_atom_start,
              s->byte_code.size - last_atom_start);

          /* Every iteration starts with the captures of the atom reset. The
             first one finds them reset: they can only be set by a previous
             iteration of an enclosing quantifier, which resets them. */
          if (need_capture_init && quant_max > 1 &&
              last_capture_count != s->capture_count) {
            if (dbuf_insert(&s->byte_code, last_atom_start, 3))
              goto out_of_memory;
            s->byte_code.buf[last_atom_start] = REOP_save_reset;
            s->byte_code.buf[last_atom_start + 1] = last_capture_count;
            s->byte_code.buf[last_atom_start + 2] = s->capture_count - 1;
          }
          len = s->byte_code.size - last_atom_start;

          /* the mandatory iterations */
          count = quant_max == INT32_MAX ? INT32_MAX : quant_max - quant_min;
          start = last_atom_start;
          if (quant_min == 0) {
            if (quant_max == 0) s->byte_code.size = last_atom_start;
          } else if (quant_min == 1 && quant_max == INT32_MAX &&
                     !need_check_adv) {
            re_emit_goto(s, REOP_split_next_first - greedy, last_atom_start);
            count = 0;
          } else {
            if (quant_min != 1) {
              if (dbuf_insert(&s->byte_code, last_atom_start, 5))
                goto out_of_memory;
              s->byte_code.buf[last_atom_start] = REOP_push_i32;
              put_u32(s->byte_code.buf + last_atom_start + 1, quant_min);
              last_atom_start += 5;
              re_emit_goto(s, REOP_loop, last_atom_start);
              re_emit_op(s, REOP_drop);
            }
            if (count > 0) {
              /* copy the atom */
              start = s->byte_code.size;
              if (dbuf_put_self(&s->byte_code, last_atom_start, len))
                goto out_of_memory;
            }
          }

          /* at most 'count' other iterations of the atom at 'start' */
          if (count > 0) {
            has_counter = (count != 1 && count != INT32_MAX);
            if (dbuf_insert(&s->byte_code, start,
                            5 * has_counter + 5 + need_check_adv))
              goto out_of_memory;
            pos = start;
            if (has_counter) {
              s->byte_code.buf[pos++] = REOP_push_i32;
              put_u32(s->byte_code.buf + pos, count);
              pos += 4;
            }
            loop_start = pos;
            s->byte_code.buf[pos] = REOP_split_goto_first + greedy;
            if (need_check_adv) {
              /* An iteration that matches the empty string fails. */
              s->byte_code.buf[pos + 5] = REOP_push_char_pos;
              if (count == INT32_MAX)
                re_emit_goto(s, REOP_bne_char_pos, loop_start);
              else
                re_emit_op_u32(s, REOP_bne_char_pos, 5);
              /* match that is always false */
              re_emit_op_u32(s, REOP_char32, -1);
            } else if (count == INT32_MAX) {
              re_emit_goto(s, REOP_goto, loop_start);
            }
            if (has_counter) re_emit_goto(s, REOP_loop, loop_start);
            put_u32(s->byte_code.buf + loop_start + 1,
                    s->byte_code.size - (loop_start + 5));
            if (has_counter) re_emit_op(s, REOP_drop);
          }
          last_atom_start = -1;
        }
        break;
      default:
        break;
    }
  }
done:
  s->buf_ptr = p;
  return 0;
out_of_memory:
  return re_parse_error(s, "out of memory");
}

static int re_parse_alternative(REParseState *s, BOOL is_backward_dir) {
  const uint8_t *p;
  int ret;
  size_t start, term_start, end, term_size;

  start = s->byte_code.size;
  for (;;) {
    p = s->buf_ptr;
    if (p >= s->buf_end) break;
    if (*p == '|' || *p == ')') break;
    term_start = s->byte_code.size;
    ret = re_parse_term(s, is_backward_dir);
    if (ret) return ret;
    if (is_backward_dir) {
      /* reverse the order of the terms (XXX: inefficient, but
         speed is not really critical here) */
      end = s->byte_code.size;
      term_size = end - term_start;
      if (dbuf_realloc(&s->byte_code, end + term_size)) return -1;
      memmove(s->byte_code.buf + start + term_size, s->byte_code.buf + start,
              end - start);
      memcpy(s->byte_code.buf + start, s->byte_code.buf + end, term_size);
    }
  }
  return 0;
}

static int re_parse_disjunction(REParseState *s, BOOL is_backward_dir) {
  int start, len, pos;

  if (unlikely(lre_check_stack_overflow(s->mem_opaque, 0)))
    return re_parse_error(s, "stack overflow");

  start = s->byte_code.size;
  if (re_parse_alternative(s, is_backward_dir)) return -1;
  while (*s->buf_ptr == '|') {
    s->buf_ptr++;

    len = s->byte_code.size - start;

    /* insert a split before the first alternative */
    if (dbuf_insert(&s->byte_code, start, 5))
      return re_parse_error(s, "out of memory");
    s->byte_code.buf[start] = REOP_split_next_first;
    put_u32(s->byte_code.buf + start + 1, len + 5);

    pos = re_emit_op_u32(s, REOP_goto, 0);

    if (re_parse_alternative(s, is_backward_dir)) return -1;

    /* patch the goto */
    if (dbuf_error(&s->byte_code)) return re_parse_error(s, "out of memory");
    len = s->byte_code.size - (pos + 4);
    put_u32(s->byte_code.buf + pos, len);
  }
  return 0;
}

/* the control flow is recursive so the analysis can be linear */
static int compute_stack_size(const uint8_t *bc_buf, int bc_buf_len) {
  int stack_size, stack_size_max, pos, opcode, len;
  uint32_t val;

  stack_size = 0;
  stack_size_max = 0;
  bc_buf += RE_HEADER_LEN;
  bc_buf_len -= RE_HEADER_LEN;
  pos = 0;
  while (pos < bc_buf_len) {
    opcode = bc_buf[pos];
    len = reopcode_info[opcode].size;
    assert(opcode < REOP_COUNT);
    assert((pos + len) <= bc_buf_len);
    switch (opcode) {
      case REOP_push_i32:
      case REOP_push_char_pos:
        stack_size++;
        if (stack_size > stack_size_max) {
          if (stack_size > STACK_SIZE_MAX) return -1;
          stack_size_max = stack_size;
        }
        break;
      case REOP_drop:
      case REOP_bne_char_pos:
        assert(stack_size > 0);
        stack_size--;
        break;
      case REOP_range:
        val = get_u16(bc_buf + pos + 1);
        len += val * 4;
        break;
      case REOP_range32:
        val = get_u16(bc_buf + pos + 1);
        len += val * 8;
        break;
    }
    pos += len;
  }
  return stack_size_max;
}

/* 'buf' must be a zero terminated UTF-8 string of length buf_len.
   Return NULL if error and allocate an error message in *perror_msg,
   otherwise the compiled bytecode and its length in plen.
*/
uint8_t *lre_compile(int *plen, char *error_msg, int error_msg_size,
                     const char *buf, size_t buf_len, int re_flags,
                     void *opaque) {
  REParseState s_s, *s = &s_s;
  int stack_size;
  BOOL is_sticky;

  memset(s, 0, sizeof(*s));
  s->mem_opaque = opaque;
  s->buf_ptr = (const uint8_t *)buf;
  s->buf_end = s->buf_ptr + buf_len;
  s->buf_start = s->buf_ptr;
  /* unicode sets mode is unicode mode with another class syntax */
  if (re_flags & LRE_FLAG_UNICODE_SETS) re_flags |= LRE_FLAG_UTF16;
  s->re_flags = re_flags;
  s->is_utf16 = ((re_flags & LRE_FLAG_UTF16) != 0);
  s->unicode_sets = ((re_flags & LRE_FLAG_UNICODE_SETS) != 0);
  is_sticky = ((re_flags & LRE_FLAG_STICKY) != 0);
  s->ignore_case = ((re_flags & LRE_FLAG_IGNORECASE) != 0);
  s->dotall = ((re_flags & LRE_FLAG_DOTALL) != 0);
  s->capture_count = 1;
  s->total_capture_count = -1;
  s->has_named_captures = -1;

  dbuf_init2(&s->byte_code, opaque, lre_realloc_addjudge);
  dbuf_init2(&s->group_names, opaque, lre_realloc_addjudge);

  dbuf_putc(&s->byte_code, re_flags); /* first element is the flags */
  dbuf_putc(&s->byte_code, 0);    /* second element is the number of captures */
  dbuf_putc(&s->byte_code, 0);    /* stack size */
  dbuf_put_u32(&s->byte_code, 0); /* bytecode length */

  if (!is_sticky) {
    /* iterate thru all positions (about the same as .*?( ... ) )
       .  We do it without an explicit loop so that lock step
       thread execution will be possible in an optimized
       implementation */
    re_emit_op_u32(s, REOP_split_goto_first, 1 + 5);
    re_emit_op(s, REOP_any);
    re_emit_op_u32(s, REOP_goto, -(5 + 1 + 5));
  }
  re_emit_op_u8(s, REOP_save_start, 0);

  if (re_parse_disjunction(s, FALSE)) {
  error:
    dbuf_free(&s->byte_code);
    dbuf_free(&s->group_names);
    pstrcpy(error_msg, error_msg_size, s->u.error_msg);
    *plen = 0;
    return NULL;
  }

  re_emit_op_u8(s, REOP_save_end, 0);

  re_emit_op(s, REOP_match);

  if (*s->buf_ptr != '\0') {
    re_parse_error(s, "extraneous characters at the end");
    goto error;
  }

  if (dbuf_error(&s->byte_code)) {
    re_parse_error(s, "out of memory");
    goto error;
  }

  stack_size = compute_stack_size(s->byte_code.buf, s->byte_code.size);
  if (stack_size < 0) {
    re_parse_error(s, "too many imbricated quantifiers");
    goto error;
  }

  s->byte_code.buf[RE_HEADER_CAPTURE_COUNT] = s->capture_count;
  s->byte_code.buf[RE_HEADER_STACK_SIZE] = stack_size;
  put_u32(s->byte_code.buf + 3, s->byte_code.size - RE_HEADER_LEN);

  /* add the named groups if needed */
  if (s->group_names.size > (s->capture_count - 1)) {
    dbuf_put(&s->byte_code, s->group_names.buf, s->group_names.size);
    s->byte_code.buf[RE_HEADER_FLAGS] |= LRE_FLAG_NAMED_GROUPS;
  }
  dbuf_free(&s->group_names);

#ifdef DUMP_REOP
  lre_dump_bytecode(s->byte_code.buf, s->byte_code.size);
#endif

  error_msg[0] = '\0';
  *plen = s->byte_code.size;
  return s->byte_code.buf;
}

static BOOL is_line_terminator(uint32_t c) {
  return (c == '\n' || c == '\r' || c == CP_LS || c == CP_PS);
}

static BOOL is_word_char(uint32_t c) {
  return ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || (c == '_'));
}

#define GET_CHAR(c, cptr, cbuf_end)                                         \
  do {                                                                      \
    if (cbuf_type == 0) {                                                   \
      c = *cptr++;                                                          \
    } else {                                                                \
      uint32_t __c1;                                                        \
      c = *(uint16_t *)cptr;                                                \
      cptr += 2;                                                            \
      if (c >= 0xd800 && c < 0xdc00 && cbuf_type == 2 && cptr < cbuf_end) { \
        __c1 = *(uint16_t *)cptr;                                           \
        if (__c1 >= 0xdc00 && __c1 < 0xe000) {                              \
          c = (((c & 0x3ff) << 10) | (__c1 & 0x3ff)) + 0x10000;             \
          cptr += 2;                                                        \
        }                                                                   \
      }                                                                     \
    }                                                                       \
  } while (0)

#define PEEK_CHAR(c, cptr, cbuf_end)                            \
  do {                                                          \
    if (cbuf_type == 0) {                                       \
      c = cptr[0];                                              \
    } else {                                                    \
      uint32_t __c1;                                            \
      c = ((uint16_t *)cptr)[0];                                \
      if (c >= 0xd800 && c < 0xdc00 && cbuf_type == 2 &&        \
          (cptr + 2) < cbuf_end) {                              \
        __c1 = ((uint16_t *)cptr)[1];                           \
        if (__c1 >= 0xdc00 && __c1 < 0xe000) {                  \
          c = (((c & 0x3ff) << 10) | (__c1 & 0x3ff)) + 0x10000; \
        }                                                       \
      }                                                         \
    }                                                           \
  } while (0)

#define PEEK_PREV_CHAR(c, cptr, cbuf_start)                     \
  do {                                                          \
    if (cbuf_type == 0) {                                       \
      c = cptr[-1];                                             \
    } else {                                                    \
      uint32_t __c1;                                            \
      c = ((uint16_t *)cptr)[-1];                               \
      if (c >= 0xdc00 && c < 0xe000 && cbuf_type == 2 &&        \
          (cptr - 4) >= cbuf_start) {                           \
        __c1 = ((uint16_t *)cptr)[-2];                          \
        if (__c1 >= 0xd800 && __c1 < 0xdc00) {                  \
          c = (((__c1 & 0x3ff) << 10) | (c & 0x3ff)) + 0x10000; \
        }                                                       \
      }                                                         \
    }                                                           \
  } while (0)

#define GET_PREV_CHAR(c, cptr, cbuf_start)                                    \
  do {                                                                        \
    if (cbuf_type == 0) {                                                     \
      cptr--;                                                                 \
      c = cptr[0];                                                            \
    } else {                                                                  \
      uint32_t __c1;                                                          \
      cptr -= 2;                                                              \
      c = ((uint16_t *)cptr)[0];                                              \
      if (c >= 0xdc00 && c < 0xe000 && cbuf_type == 2 && cptr > cbuf_start) { \
        __c1 = ((uint16_t *)cptr)[-1];                                        \
        if (__c1 >= 0xd800 && __c1 < 0xdc00) {                                \
          cptr -= 2;                                                          \
          c = (((__c1 & 0x3ff) << 10) | (c & 0x3ff)) + 0x10000;               \
        }                                                                     \
      }                                                                       \
    }                                                                         \
  } while (0)

#define PREV_CHAR(cptr, cbuf_start)                           \
  do {                                                        \
    if (cbuf_type == 0) {                                     \
      cptr--;                                                 \
    } else {                                                  \
      cptr -= 2;                                              \
      if (cbuf_type == 2) {                                   \
        c = ((uint16_t *)cptr)[0];                            \
        if (c >= 0xdc00 && c < 0xe000 && cptr > cbuf_start) { \
          c = ((uint16_t *)cptr)[-1];                         \
          if (c >= 0xd800 && c < 0xdc00) cptr -= 2;           \
        }                                                     \
      }                                                       \
    }                                                         \
  } while (0)

typedef uintptr_t StackInt;

typedef enum {
  RE_EXEC_STATE_SPLIT,
  RE_EXEC_STATE_LOOKAHEAD,
  RE_EXEC_STATE_NEGATIVE_LOOKAHEAD,
  RE_EXEC_STATE_GREEDY_QUANT,
} REExecStateEnum;

/* The backtracking stack holds frames and undo records. A frame saves where
   to resume after a failure. Each undo record above a frame holds the address
   and the previous value of a capture or counter written after the frame was
   pushed, so backtracking restores only what changed instead of copying all
   the captures and counters at every split. */
typedef union {
  uintptr_t val;
  const uint8_t *ptr;
} StackElem;

/* frame fields, as offsets from the end of the frame ('bp') */
#define FRAME_PC (-5)
#define FRAME_CPTR (-4)
#define FRAME_PREV_BP (-3) /* offset of the end of the enclosing frame */
#define FRAME_STATE (-2)   /* REExecStateEnum | (counter stack length << 2) */
/* RE_EXEC_STATE_GREEDY_QUANT: number of matches that can still be given
   back. Lookaheads: offset of the end of the enclosing lookahead frame, 0 if
   none. */
#define FRAME_EXTRA (-1)
#define FRAME_SIZE 5

typedef struct {
  const uint8_t *cbuf;
  const uint8_t *cbuf_end;
  /* 0 = 8 bit chars, 1 = 16 bit chars, 2 = 16 bit chars, UTF-16 */
  int cbuf_type;
  int capture_count;
  int stack_size_max;
  BOOL multi_line;
  BOOL ignore_case;
  BOOL is_utf16;
  void *opaque; /* used for stack overflow check */

  StackElem *stack_buf;
  size_t stack_size;
  /* avoids an allocation for most matches */
  StackElem static_stack_buf[64];
} REExecContext;

static no_inline int stack_realloc(REExecContext *s, size_t n) {
  StackElem *new_stack;
  size_t new_size;

  new_size = s->stack_size * 3 / 2;
  if (new_size < n) new_size = n;
  if (s->stack_buf == s->static_stack_buf) {
    new_stack = static_cast<StackElem *>(
        lre_realloc_addjudge(s->opaque, NULL, new_size * sizeof(StackElem), 1));
    if (!new_stack) return -1;
    memcpy(new_stack, s->stack_buf, s->stack_size * sizeof(StackElem));
  } else {
    new_stack = static_cast<StackElem *>(lre_realloc_addjudge(
        s->opaque, s->stack_buf, new_size * sizeof(StackElem), 1));
    if (!new_stack) return -1;
  }
  s->stack_size = new_size;
  s->stack_buf = new_stack;
  return 0;
}

/* return TRUE if the different characters 'c1' and 'c2' match each other */
static BOOL lre_equal_ignore_case(REExecContext *s, uint32_t c1, uint32_t c2) {
  if (!s->ignore_case) return FALSE;
  c1 = lre_canonicalize(c1, s->is_utf16);
  c2 = lre_canonicalize(c2, s->is_utf16);
  return c1 == c2 || (s->is_utf16 && lre_case_fold_pair(c1) == c2);
}

static inline BOOL lre_is_word_char(REExecContext *s, uint32_t c) {
  if (likely(c < 128)) return is_word_char(c);
  /* they fold to 's' and 'k' */
  return (c == 0x017f || c == 0x212a) && s->ignore_case && s->is_utf16;
}

/* 'pc' points to the range count of REOP_range */
static inline BOOL lre_range_match(const uint8_t *pc, uint32_t c) {
  uint32_t n, low, high, idx_min, idx_max, idx;

  n = get_u16(pc); /* n must be >= 1 */
  pc += 2;
  low = get_u16(pc + 0 * 4);
  if (c < low) return FALSE;
  idx_max = n - 1;
  high = get_u16(pc + idx_max * 4 + 2);
  /* 0xffff in for last value means +infinity */
  if (unlikely(c >= 0xffff) && high == 0xffff) return TRUE;
  if (c > high) return FALSE;
  idx_min = 0;
  while (idx_min <= idx_max) {
    idx = (idx_min + idx_max) / 2;
    low = get_u16(pc + idx * 4);
    high = get_u16(pc + idx * 4 + 2);
    if (c < low)
      idx_max = idx - 1;
    else if (c > high)
      idx_min = idx + 1;
    else
      return TRUE;
  }
  return FALSE;
}

/* 'pc' points to the range count of REOP_range32 */
static inline BOOL lre_range32_match(const uint8_t *pc, uint32_t c) {
  uint32_t n, low, high, idx_min, idx_max, idx;

  n = get_u16(pc); /* n must be >= 1 */
  pc += 2;
  low = get_u32(pc + 0 * 8);
  if (c < low) return FALSE;
  idx_max = n - 1;
  high = get_u32(pc + idx_max * 8 + 4);
  if (c > high) return FALSE;
  idx_min = 0;
  while (idx_min <= idx_max) {
    idx = (idx_min + idx_max) / 2;
    low = get_u32(pc + idx * 8);
    high = get_u32(pc + idx * 8 + 4);
    if (c < low)
      idx_max = idx - 1;
    else if (c > high)
      idx_min = idx + 1;
    else
      return TRUE;
  }
  return FALSE;
}

/* 'pc' points to a REOP_char, REOP_char32, REOP_range or REOP_range32
   opcode. Return TRUE if 'c' passes it. */
static inline BOOL lre_char_op_match(REExecContext *s, const uint8_t *pc,
                                     uint32_t c) {
  if (s->ignore_case) c = lre_canonicalize(c, s->is_utf16);
  switch (pc[0]) {
    case REOP_char:
      return c == get_u16(pc + 1);
    case REOP_char32:
      return c == get_u32(pc + 1);
    case REOP_range:
      return lre_range_match(pc + 1, c);
    default:
      return lre_range32_match(pc + 1, c);
  }
}

/* Return the size of the opcode at 'pc' if it tests exactly one character,
   or -1. */
static int lre_get_char_op_size(const uint8_t *pc) {
  switch (pc[0]) {
    case REOP_char:
      return 3;
    case REOP_char32:
      return 5;
    case REOP_dot:
    case REOP_any:
      return 1;
    case REOP_range:
      return 3 + 4 * get_u16(pc + 1);
    case REOP_range32:
      return 3 + 8 * get_u16(pc + 1);
    default:
      return -1;
  }
}

/* Match the one character opcode at 'pc'. Return the position after the
   character, or NULL. */
static inline const uint8_t *lre_match_char_op(REExecContext *s,
                                               const uint8_t *pc,
                                               const uint8_t *cptr) {
  int cbuf_type = s->cbuf_type;
  const uint8_t *cbuf_end = s->cbuf_end;
  uint32_t c;

  if (cptr >= cbuf_end) return NULL;
  GET_CHAR(c, cptr, cbuf_end);
  switch (pc[0]) {
    case REOP_dot:
      return is_line_terminator(c) ? NULL : cptr;
    case REOP_any:
      return cptr;
    default:
      return lre_char_op_match(s, pc, c) ? cptr : NULL;
  }
}

/* return 1 if match, 0 if not match or -1 if error. With 'no_recurse', run
   the atom of a simple quantifier and return its end position or 0. */
static intptr_t lre_exec_backtrack(REExecContext *s, uint8_t **capture,
                                   StackInt *stack, int stack_len,
                                   const uint8_t *pc, const uint8_t *cptr,
                                   BOOL no_recurse) {
  int opcode, type;
  int cbuf_type;
  uint32_t val, c;
  const uint8_t *cbuf_end;
  StackElem *sp, *bp, *stack_end;
  uintptr_t la; /* offset of the end of the innermost lookahead frame */

  if (unlikely(lre_check_stack_overflow(s->opaque, 0))) return -1;

  cbuf_type = s->cbuf_type;
  cbuf_end = s->cbuf_end;
  sp = s->stack_buf;
  bp = s->stack_buf;
  stack_end = s->stack_buf + s->stack_size;
  la = 0;

#define CHECK_STACK_SPACE(n)                                \
  do {                                                      \
    if (unlikely((size_t)(stack_end - sp) < (size_t)(n))) { \
      size_t saved_sp = sp - s->stack_buf;                  \
      size_t saved_bp = bp - s->stack_buf;                  \
      if (stack_realloc(s, saved_sp + (n))) return -1;      \
      stack_end = s->stack_buf + s->stack_size;             \
      sp = s->stack_buf + saved_sp;                         \
      bp = s->stack_buf + saved_bp;                         \
    }                                                       \
  } while (0)

/* set a capture or a counter and record its previous value */
#define SAVE_SLOT(slot, value)             \
  do {                                     \
    uintptr_t __v = (uintptr_t)(value);    \
    uintptr_t __old;                       \
    memcpy(&__old, (slot), sizeof(__old)); \
    if (__old != __v) {                    \
      CHECK_STACK_SPACE(2);                \
      sp[0].val = (uintptr_t)(slot);       \
      sp[1].val = __old;                   \
      sp += 2;                             \
      memcpy((slot), &__v, sizeof(__v));   \
    }                                      \
  } while (0)

/* restore the slots set since the stack top was 'limit' */
#define UNDO_TO(limit)                                            \
  do {                                                            \
    while (sp > (limit)) {                                        \
      memcpy((void *)sp[-2].val, &sp[-1].val, sizeof(uintptr_t)); \
      sp -= 2;                                                    \
    }                                                             \
  } while (0)

#define PUSH_FRAME(type, pc1, cptr1, extra)                      \
  do {                                                           \
    CHECK_STACK_SPACE(FRAME_SIZE);                               \
    sp[0].ptr = (pc1);                                           \
    sp[1].ptr = (cptr1);                                         \
    sp[2].val = bp - s->stack_buf;                               \
    sp[3].val = (uintptr_t)(type) | ((uintptr_t)stack_len << 2); \
    sp[4].val = (extra);                                         \
    sp += FRAME_SIZE;                                            \
    bp = sp;                                                     \
  } while (0)

  for (;;) {
    opcode = *pc++;
    switch (opcode) {
      case REOP_match:
        if (no_recurse) return (intptr_t)cptr;
        if (!la) return 1;
        if (((s->stack_buf + la)[FRAME_STATE].val & 3) ==
            RE_EXEC_STATE_LOOKAHEAD) {
          /* The lookahead matched: drop the frames pushed since it started
             but keep their undo records, which still apply if a later
             failure backtracks past the lookahead. */
          StackElem *la_bp = s->stack_buf + la;
          StackElem *sp_top = sp, *sp1, *next_sp;
          BOOL is_la;
          for (;;) {
            is_la = (bp == la_bp);
            sp1 = sp;
            sp = bp;
            if (is_la) {
              pc = sp[FRAME_PC].ptr;
              cptr = sp[FRAME_CPTR].ptr;
              stack_len = sp[FRAME_STATE].val >> 2;
              la = sp[FRAME_EXTRA].val;
            }
            bp = s->stack_buf + sp[FRAME_PREV_BP].val;
            /* remember where the undo records above this frame end */
            sp[FRAME_EXTRA].val = (uintptr_t)sp1;
            sp -= FRAME_SIZE;
            if (is_la) break;
          }
          sp1 = sp;
          while (sp1 < sp_top) {
            next_sp = (StackElem *)sp1[FRAME_SIZE + FRAME_EXTRA].val;
            sp1 += FRAME_SIZE;
            while (sp1 < next_sp) *sp++ = *sp1++;
          }
        } else {
          /* The negative lookahead matched, so it fails: undo everything
             since it started, then backtrack. */
          StackElem *la_bp = s->stack_buf + la;
          BOOL is_la;
          for (;;) {
            is_la = (bp == la_bp);
            UNDO_TO(bp);
            sp = bp - FRAME_SIZE;
            if (is_la) la = bp[FRAME_EXTRA].val;
            bp = s->stack_buf + bp[FRAME_PREV_BP].val;
            if (is_la) break;
          }
          goto no_match;
        }
        break;
      no_match:
        if (no_recurse) return 0;
        for (;;) {
          if (bp == s->stack_buf) {
            UNDO_TO(s->stack_buf);
            return 0;
          }
          UNDO_TO(bp);
          type = bp[FRAME_STATE].val & 3;
          stack_len = bp[FRAME_STATE].val >> 2;
          pc = bp[FRAME_PC].ptr;
          cptr = bp[FRAME_CPTR].ptr;
          if (type == RE_EXEC_STATE_GREEDY_QUANT) {
            uint32_t char_count, i;
            /* give back one more match of the quantified atom */
            char_count = get_u32(pc + 12);
            for (i = 0; i < char_count; i++) {
              PREV_CHAR(cptr, s->cbuf);
            }
            bp[FRAME_CPTR].ptr = cptr;
            pc = (pc + 16) + (int)get_u32(pc);
            if (--bp[FRAME_EXTRA].val == 0) {
              sp = bp - FRAME_SIZE;
              bp = s->stack_buf + bp[FRAME_PREV_BP].val;
            }
            break;
          }
          sp = bp - FRAME_SIZE;
          if (type != RE_EXEC_STATE_SPLIT) la = bp[FRAME_EXTRA].val;
          bp = s->stack_buf + bp[FRAME_PREV_BP].val;
          /* a failed lookahead also fails the enclosing alternative */
          if (type != RE_EXEC_STATE_LOOKAHEAD) break;
        }
        break;
      case REOP_char32:
        val = get_u32(pc);
        pc += 4;
        goto test_char;
      case REOP_char:
        val = get_u16(pc);
        pc += 2;
      test_char:
        if (cptr >= cbuf_end) goto no_match;
        GET_CHAR(c, cptr, cbuf_end);
        if (s->ignore_case) {
          c = lre_canonicalize(c, s->is_utf16);
        }
        if (val != c) goto no_match;
        break;
      case REOP_split_goto_first:
      case REOP_split_next_first: {
        const uint8_t *pc1;

        val = get_u32(pc);
        pc += 4;
        if (opcode == REOP_split_next_first) {
          pc1 = pc + (int)val;
        } else {
          pc1 = pc;
          pc = pc + (int)val;
        }
        PUSH_FRAME(RE_EXEC_STATE_SPLIT, pc1, cptr, 0);
        break;
      }
      case REOP_lookahead:
      case REOP_negative_lookahead:
        val = get_u32(pc);
        pc += 4;
        PUSH_FRAME(RE_EXEC_STATE_LOOKAHEAD + opcode - REOP_lookahead,
                   pc + (int)val, cptr, la);
        la = bp - s->stack_buf;
        break;

      case REOP_goto:
        val = get_u32(pc);
        pc += 4 + (int)val;
        break;
      case REOP_line_start:
        if (cptr == s->cbuf) break;
        if (!s->multi_line) goto no_match;
        PEEK_PREV_CHAR(c, cptr, s->cbuf);
        if (!is_line_terminator(c)) goto no_match;
        break;
      case REOP_line_end:
        if (cptr == cbuf_end) break;
        if (!s->multi_line) goto no_match;
        PEEK_CHAR(c, cptr, cbuf_end);
        if (!is_line_terminator(c)) goto no_match;
        break;
      case REOP_dot:
        if (cptr == cbuf_end) goto no_match;
        GET_CHAR(c, cptr, cbuf_end);
        if (is_line_terminator(c)) goto no_match;
        break;
      case REOP_any:
        if (cptr == cbuf_end) goto no_match;
        GET_CHAR(c, cptr, cbuf_end);
        break;
      case REOP_save_start:
      case REOP_save_end:
        val = *pc++;
        assert(val < s->capture_count);
        SAVE_SLOT(&capture[2 * val + opcode - REOP_save_start], cptr);
        break;
      case REOP_save_reset: {
        uint32_t val2;
        val = pc[0];
        val2 = pc[1];
        pc += 2;
        assert(val2 < s->capture_count);
        while (val <= val2) {
          SAVE_SLOT(&capture[2 * val], NULL);
          SAVE_SLOT(&capture[2 * val + 1], NULL);
          val++;
        }
      } break;
      case REOP_push_i32:
        val = get_u32(pc);
        pc += 4;
        SAVE_SLOT(&stack[stack_len], val);
        stack_len++;
        break;
      case REOP_drop:
        stack_len--;
        break;
      case REOP_loop:
        val = get_u32(pc);
        pc += 4;
        SAVE_SLOT(&stack[stack_len - 1], stack[stack_len - 1] - 1);
        if (stack[stack_len - 1] != 0) {
          pc += (int)val;
        }
        break;
      case REOP_push_char_pos:
        SAVE_SLOT(&stack[stack_len], cptr);
        stack_len++;
        break;
      case REOP_bne_char_pos:
        val = get_u32(pc);
        pc += 4;
        if (stack[--stack_len] != (uintptr_t)cptr) pc += (int)val;
        break;
      case REOP_word_boundary:
      case REOP_not_word_boundary: {
        BOOL v1, v2;
        /* char before */
        if (cptr == s->cbuf) {
          v1 = FALSE;
        } else {
          PEEK_PREV_CHAR(c, cptr, s->cbuf);
          v1 = lre_is_word_char(s, c);
        }
        /* current char */
        if (cptr >= cbuf_end) {
          v2 = FALSE;
        } else {
          PEEK_CHAR(c, cptr, cbuf_end);
          v2 = lre_is_word_char(s, c);
        }
        if (v1 ^ v2 ^ (REOP_not_word_boundary - opcode)) goto no_match;
      } break;
      case REOP_back_reference:
      case REOP_backward_back_reference: {
        const uint8_t *cptr1, *cptr1_end, *cptr1_start;
        uint32_t c1, c2;

        val = *pc++;
        if (val >= s->capture_count) goto no_match;
        cptr1_start = capture[2 * val];
        cptr1_end = capture[2 * val + 1];
        if (!cptr1_start || !cptr1_end) break;
        if (opcode == REOP_back_reference) {
          cptr1 = cptr1_start;
          while (cptr1 < cptr1_end) {
            if (cptr >= cbuf_end) goto no_match;
            GET_CHAR(c1, cptr1, cptr1_end);
            GET_CHAR(c2, cptr, cbuf_end);
            if (c1 != c2 && !lre_equal_ignore_case(s, c1, c2)) goto no_match;
          }
        } else {
          cptr1 = cptr1_end;
          while (cptr1 > cptr1_start) {
            if (cptr == s->cbuf) goto no_match;
            GET_PREV_CHAR(c1, cptr1, cptr1_start);
            GET_PREV_CHAR(c2, cptr, s->cbuf);
            if (c1 != c2 && !lre_equal_ignore_case(s, c1, c2)) goto no_match;
          }
        }
      } break;
      case REOP_range:
        if (cptr >= cbuf_end) goto no_match;
        GET_CHAR(c, cptr, cbuf_end);
        if (s->ignore_case) {
          c = lre_canonicalize(c, s->is_utf16);
        }
        if (!lre_range_match(pc, c)) goto no_match;
        pc += 2 + 4 * get_u16(pc);
        break;
      case REOP_range32:
        if (cptr >= cbuf_end) goto no_match;
        GET_CHAR(c, cptr, cbuf_end);
        if (s->ignore_case) {
          c = lre_canonicalize(c, s->is_utf16);
        }
        if (!lre_range32_match(pc, c)) goto no_match;
        pc += 2 + 8 * get_u16(pc);
        break;
      case REOP_prev:
        /* go to the previous char */
        if (cptr == s->cbuf) goto no_match;
        PREV_CHAR(cptr, s->cbuf);
        break;
      case REOP_simple_greedy_quant: {
        uint32_t next_pos, quant_min, quant_max;
        size_t q;
        intptr_t res;
        const uint8_t *pc1;

        next_pos = get_u32(pc);
        quant_min = get_u32(pc + 4);
        quant_max = get_u32(pc + 8);
        pc += 16;
        pc1 = pc;
        pc += (int)next_pos;

        q = 0;
        if ((int)next_pos == lre_get_char_op_size(pc1) + 1) {
          /* the atom is a single character test: match it in place */
          const uint8_t *cptr1;
          while ((q < quant_max || quant_max == INT32_MAX) &&
                 (cptr1 = lre_match_char_op(s, pc1, cptr)) != NULL) {
            cptr = cptr1;
            q++;
          }
        } else {
          for (;;) {
            res = lre_exec_backtrack(s, capture, stack, stack_len, pc1, cptr,
                                     TRUE);
            if (res == -1) return res;
            if (!res) break;
            cptr = (uint8_t *)res;
            q++;
            if (q >= quant_max && quant_max != INT32_MAX) break;
          }
        }
        if (q < quant_min) goto no_match;
        if (q > quant_min) {
          /* will examine all matches down to quant_min */
          PUSH_FRAME(RE_EXEC_STATE_GREEDY_QUANT, pc1 - 16, cptr, q - quant_min);
        }
      } break;
      default:
        abort();
    }
  }
#undef CHECK_STACK_SPACE
#undef SAVE_SLOT
#undef UNDO_TO
#undef PUSH_FRAME
}

/* the '.*?' prefix that lre_compile() emits when the sticky flag is not set */
#define RE_SEARCH_PREFIX_LEN (5 + 1 + 5)

static BOOL lre_has_search_prefix(const uint8_t *pc) {
  return pc[0] == REOP_split_goto_first && get_u32(pc + 1) == 1 + 5 &&
         pc[5] == REOP_any && pc[6] == REOP_goto &&
         get_u32(pc + 7) == (uint32_t)-RE_SEARCH_PREFIX_LEN;
}

/* Return the first character test that a match of 'pc' must pass at its
   start position, or NULL if there may be none. */
static const uint8_t *lre_get_first_char_test(const uint8_t *pc) {
  for (;;) {
    switch (pc[0]) {
      case REOP_save_start:
      case REOP_save_end:
        pc += 2;
        break;
      case REOP_simple_greedy_quant:
        if (get_u32(pc + 5) == 0) return NULL; /* quant_min */
        pc += 17;
        break;
      case REOP_char:
      case REOP_char32:
      case REOP_range:
      case REOP_range32:
        return pc;
      default:
        return NULL;
    }
  }
}

/* Try 'pc' at each position from 'cptr' in turn, as the search prefix
   does, without pushing a frame for each position. Positions where the first
   character test fails are skipped. */
static intptr_t lre_exec_search(REExecContext *s, uint8_t **capture,
                                StackInt *stack, const uint8_t *pc,
                                const uint8_t *cptr) {
  int cbuf_type = s->cbuf_type;
  const uint8_t *cbuf_end = s->cbuf_end;
  const uint8_t *test = lre_get_first_char_test(pc);
  const uint8_t *cptr1;
  uint32_t c, first_char = 0;
  BOOL scan_char = FALSE;
  intptr_t ret;

  if (test && test[0] == REOP_char && !s->ignore_case) {
    first_char = get_u16(test + 1);
    /* in UTF-16 mode a surrogate can be the second half of a pair, where
       no match starts */
    scan_char = cbuf_type != 2 || first_char < 0xd800 || first_char >= 0xe000;
  }
  for (;;) {
    if (scan_char) {
      if (cbuf_type == 0) {
        if (first_char > 0xff) return 0;
        cptr = static_cast<const uint8_t *>(
            memchr(cptr, first_char, cbuf_end - cptr));
        if (!cptr) return 0;
      } else {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(cptr);
        const uint16_t *end = reinterpret_cast<const uint16_t *>(cbuf_end);
        while (p < end && *p != first_char) p++;
        if (p >= end) return 0;
        cptr = reinterpret_cast<const uint8_t *>(p);
      }
    } else if (test) {
      for (;;) {
        if (cptr >= cbuf_end) return 0;
        cptr1 = cptr;
        GET_CHAR(c, cptr1, cbuf_end);
        if (lre_char_op_match(s, test, c)) break;
        cptr = cptr1;
      }
    }
    ret = lre_exec_backtrack(s, capture, stack, 0, pc, cptr, FALSE);
    if (ret != 0) return ret;
    if (cptr >= cbuf_end) return 0;
    GET_CHAR(c, cptr, cbuf_end);
  }
}

/* Return 1 if match, 0 if not match or -1 if error. cindex is the
   starting position of the match and must be such as 0 <= cindex <=
   clen. */
int lre_exec(uint8_t **capture, const uint8_t *bc_buf, const uint8_t *cbuf,
             int cindex, int clen, int cbuf_type, void *opaque) {
  REExecContext s_s, *s = &s_s;
  int re_flags, i, alloca_size;
  intptr_t ret;
  StackInt *stack_buf;
  const uint8_t *pc, *cptr;

  re_flags = bc_buf[RE_HEADER_FLAGS];
  s->multi_line = (re_flags & LRE_FLAG_MULTILINE) != 0;
  s->ignore_case = (re_flags & LRE_FLAG_IGNORECASE) != 0;
  s->is_utf16 = (re_flags & LRE_FLAG_UTF16) != 0;
  s->capture_count = bc_buf[RE_HEADER_CAPTURE_COUNT];
  s->stack_size_max = bc_buf[RE_HEADER_STACK_SIZE];
  s->cbuf = cbuf;
  s->cbuf_end = cbuf + (clen << cbuf_type);
  s->cbuf_type = cbuf_type;
  if (s->cbuf_type == 1 && s->is_utf16) s->cbuf_type = 2;
  s->opaque = opaque;

  s->stack_buf = s->static_stack_buf;
  s->stack_size = countof(s->static_stack_buf);

  for (i = 0; i < s->capture_count * 2; i++) capture[i] = NULL;
  alloca_size = s->stack_size_max * sizeof(stack_buf[0]);
  if (unlikely(lre_check_stack_overflow(s->opaque, alloca_size))) return -1;
#if !defined(_WIN32)
  stack_buf = static_cast<StackInt *>(alloca(alloca_size));
#else
  stack_buf = static_cast<StackInt *>(_alloca(alloca_size));
#endif
  /* counters are compared with their new value before being recorded */
  memset(stack_buf, 0, alloca_size);
  pc = bc_buf + RE_HEADER_LEN;
  cptr = cbuf + (cindex << cbuf_type);
  if (lre_has_search_prefix(pc)) {
    ret =
        lre_exec_search(s, capture, stack_buf, pc + RE_SEARCH_PREFIX_LEN, cptr);
  } else {
    ret = lre_exec_backtrack(s, capture, stack_buf, 0, pc, cptr, FALSE);
  }

  if (s->stack_buf != s->static_stack_buf)
    lre_realloc_addjudge(s->opaque, s->stack_buf, 0, 1);

  return ret;
}

int lre_get_capture_count(const uint8_t *bc_buf) {
  return bc_buf[RE_HEADER_CAPTURE_COUNT];
}

int lre_get_flags(const uint8_t *bc_buf) { return bc_buf[RE_HEADER_FLAGS]; }

void lre_free(void *ptr) {
  free(ptr);
  return;
}

#ifdef TEST

BOOL lre_check_stack_overflow(void *opaque, size_t alloca_size) {
  return FALSE;
}

void *lre_realloc(__attribute__((unused)) void *opaque, void *ptr, size_t size,
                  __attribute__((unused)) int alloc_tag) {
  return realloc(ptr, size);
}

int main(int argc, char **argv) {
  int len, ret, i;
  uint8_t *bc;
  char error_msg[64];
  uint8_t *capture[CAPTURE_COUNT_MAX * 2];
  const char *input;
  int input_len, capture_count;

  if (argc < 3) {
    printf("usage: %s regexp input\n", argv[0]);
    exit(1);
  }
  bc = lre_compile(&len, error_msg, sizeof(error_msg), argv[1], strlen(argv[1]),
                   0, NULL);
  if (!bc) {
    fprintf(stderr, "error: %s\n", error_msg);
    exit(1);
  }

  input = argv[2];
  input_len = strlen(input);

  ret = lre_exec(capture, bc, (uint8_t *)input, 0, input_len, 0, NULL);
  printf("ret=%d\n", ret);
  if (ret == 1) {
    capture_count = lre_get_capture_count(bc);
    for (i = 0; i < 2 * capture_count; i++) {
      uint8_t *ptr;
      ptr = capture[i];
      printf("%d: ", i);
      if (!ptr)
        printf("<nil>");
      else
        printf("%u", (int)(ptr - (uint8_t *)input));
      printf("\n");
    }
  }
  // free bc
  free(bc);
  return 0;
}
#endif

#pragma clang diagnostic pop
