#include "dap_json.h"
#include "lutro.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* reader                                                                    */

typedef struct
{
   const char *p;
   const char *end;
   int depth;
} dj_reader;

static dj_value *dj_parse_value(dj_reader *r);

static void dj_skip_ws(dj_reader *r)
{
   while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r'))
      r->p++;
}

static dj_value *dj_new(dj_type type)
{
   dj_value *v = lutro_calloc(1, sizeof(dj_value));
   if (v)
      v->type = type;
   return v;
}

void dj_free(dj_value *value)
{
   while (value)
   {
      dj_value *next = value->next;
      dj_free(value->child);
      if (value->string)
         lutro_free(value->string);
      if (value->key)
         lutro_free(value->key);
      lutro_free(value);
      value = next;
   }
}

static int dj_hex4(dj_reader *r, unsigned *out)
{
   unsigned v = 0;
   int i;
   if (r->end - r->p < 4)
      return 0;
   for (i = 0; i < 4; i++)
   {
      char c = *r->p++;
      v <<= 4;
      if (c >= '0' && c <= '9')      v |= (unsigned)(c - '0');
      else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
      else return 0;
   }
   *out = v;
   return 1;
}

static size_t dj_put_utf8(char *dst, unsigned cp)
{
   if (cp < 0x80)
   {
      dst[0] = (char)cp;
      return 1;
   }
   if (cp < 0x800)
   {
      dst[0] = (char)(0xC0 | (cp >> 6));
      dst[1] = (char)(0x80 | (cp & 0x3F));
      return 2;
   }
   if (cp < 0x10000)
   {
      dst[0] = (char)(0xE0 | (cp >> 12));
      dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
      dst[2] = (char)(0x80 | (cp & 0x3F));
      return 3;
   }
   dst[0] = (char)(0xF0 | (cp >> 18));
   dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
   dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
   dst[3] = (char)(0x80 | (cp & 0x3F));
   return 4;
}

// Parses a string starting after the opening quote. Returns a new NUL
// terminated buffer. Escapes never make the result longer than the input.
static char *dj_parse_string_raw(dj_reader *r)
{
   const char *start = r->p;
   char *out = lutro_malloc((size_t)(r->end - start) + 1);
   size_t n = 0;

   if (!out)
      return NULL;

   while (r->p < r->end)
   {
      char c = *r->p++;
      if (c == '"')
      {
         out[n] = 0;
         return out;
      }
      if ((unsigned char)c < 0x20)
         break;
      if (c != '\\')
      {
         out[n++] = c;
         continue;
      }
      if (r->p >= r->end)
         break;
      c = *r->p++;
      switch (c)
      {
         case '"':  out[n++] = '"';  break;
         case '\\': out[n++] = '\\'; break;
         case '/':  out[n++] = '/';  break;
         case 'b':  out[n++] = '\b'; break;
         case 'f':  out[n++] = '\f'; break;
         case 'n':  out[n++] = '\n'; break;
         case 'r':  out[n++] = '\r'; break;
         case 't':  out[n++] = '\t'; break;
         case 'u':
         {
            unsigned cp, lo;
            if (!dj_hex4(r, &cp))
               goto fail;
            if (cp >= 0xD800 && cp <= 0xDBFF && r->end - r->p >= 6 && r->p[0] == '\\' && r->p[1] == 'u')
            {
               const char *save = r->p;
               r->p += 2;
               if (dj_hex4(r, &lo) && lo >= 0xDC00 && lo <= 0xDFFF)
                  cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
               else
                  r->p = save;
            }
            n += dj_put_utf8(out + n, cp);
            break;
         }
         default:
            goto fail;
      }
   }

fail:
   lutro_free(out);
   return NULL;
}

static dj_value *dj_parse_container(dj_reader *r, int is_object)
{
   dj_value *v = dj_new(is_object ? DJ_OBJECT : DJ_ARRAY);
   dj_value **tail;
   char close = is_object ? '}' : ']';

   if (!v)
      return NULL;
   if (++r->depth > DJ_MAX_DEPTH)
      goto fail;

   tail = &v->child;
   dj_skip_ws(r);
   if (r->p < r->end && *r->p == close)
   {
      r->p++;
      r->depth--;
      return v;
   }

   for (;;)
   {
      char *key = NULL;
      dj_value *item;

      dj_skip_ws(r);
      if (is_object)
      {
         if (r->p >= r->end || *r->p != '"')
            goto fail;
         r->p++;
         key = dj_parse_string_raw(r);
         if (!key)
            goto fail;
         dj_skip_ws(r);
         if (r->p >= r->end || *r->p != ':')
         {
            lutro_free(key);
            goto fail;
         }
         r->p++;
      }

      item = dj_parse_value(r);
      if (!item)
      {
         if (key)
            lutro_free(key);
         goto fail;
      }
      item->key = key;
      *tail = item;
      tail = &item->next;

      dj_skip_ws(r);
      if (r->p >= r->end)
         goto fail;
      if (*r->p == ',')
      {
         r->p++;
         continue;
      }
      if (*r->p == close)
      {
         r->p++;
         r->depth--;
         return v;
      }
      goto fail;
   }

fail:
   dj_free(v);
   return NULL;
}

static int dj_match(dj_reader *r, const char *word)
{
   size_t len = strlen(word);
   if ((size_t)(r->end - r->p) < len || memcmp(r->p, word, len) != 0)
      return 0;
   r->p += len;
   return 1;
}

static dj_value *dj_parse_value(dj_reader *r)
{
   dj_skip_ws(r);
   if (r->p >= r->end)
      return NULL;

   switch (*r->p)
   {
      case '{':
         r->p++;
         return dj_parse_container(r, 1);
      case '[':
         r->p++;
         return dj_parse_container(r, 0);
      case '"':
      {
         dj_value *v;
         char *s;
         r->p++;
         s = dj_parse_string_raw(r);
         if (!s)
            return NULL;
         v = dj_new(DJ_STRING);
         if (!v)
         {
            lutro_free(s);
            return NULL;
         }
         v->string = s;
         return v;
      }
      case 't':
         return dj_match(r, "true") ? dj_new(DJ_TRUE) : NULL;
      case 'f':
         return dj_match(r, "false") ? dj_new(DJ_FALSE) : NULL;
      case 'n':
         return dj_match(r, "null") ? dj_new(DJ_NULL) : NULL;
      default:
      {
         char tmp[64];
         size_t n = 0;
         char *endp;
         dj_value *v;
         while (r->p + n < r->end && n < sizeof(tmp) - 1 && strchr("+-0123456789.eE", r->p[n]))
         {
            tmp[n] = r->p[n];
            n++;
         }
         if (n == 0)
            return NULL;
         tmp[n] = 0;
         v = dj_new(DJ_NUMBER);
         if (!v)
            return NULL;
         v->number = strtod(tmp, &endp);
         if (endp != tmp + n)
         {
            dj_free(v);
            return NULL;
         }
         r->p += n;
         return v;
      }
   }
}

dj_value *dj_parse(const char *text, size_t len)
{
   dj_reader r;
   dj_value *v;

   r.p = text;
   r.end = text + len;
   r.depth = 0;

   v = dj_parse_value(&r);
   if (!v)
      return NULL;
   dj_skip_ws(&r);
   if (r.p != r.end)
   {
      dj_free(v);
      return NULL;
   }
   return v;
}

dj_value *dj_get(const dj_value *object, const char *key)
{
   dj_value *it;
   if (!object || object->type != DJ_OBJECT)
      return NULL;
   for (it = object->child; it; it = it->next)
      if (it->key && !strcmp(it->key, key))
         return it;
   return NULL;
}

const char *dj_get_string(const dj_value *object, const char *key, const char *fallback)
{
   dj_value *v = dj_get(object, key);
   return (v && v->type == DJ_STRING) ? v->string : fallback;
}

double dj_get_number(const dj_value *object, const char *key, double fallback)
{
   dj_value *v = dj_get(object, key);
   return (v && v->type == DJ_NUMBER) ? v->number : fallback;
}

int dj_get_bool(const dj_value *object, const char *key, int fallback)
{
   dj_value *v = dj_get(object, key);
   if (!v)
      return fallback;
   if (v->type == DJ_TRUE)
      return 1;
   if (v->type == DJ_FALSE)
      return 0;
   return fallback;
}

/* ------------------------------------------------------------------------ */
/* writer                                                                    */

void dj_buf_init(dj_buf *b)
{
   memset(b, 0, sizeof(*b));
   b->first[0] = 1;
}

void dj_buf_free(dj_buf *b)
{
   if (b->data)
      lutro_free(b->data);
   dj_buf_init(b);
}

const char *dj_buf_str(dj_buf *b)
{
   return b->data ? b->data : "";
}

static void dj_reserve(dj_buf *b, size_t extra)
{
   size_t need = b->len + extra + 1;
   char *grown;
   size_t cap;

   if (need <= b->cap)
      return;
   cap = b->cap ? b->cap : 256;
   while (cap < need)
      cap *= 2;
   grown = lutro_realloc(b->data, cap);
   if (!grown)
      abort();
   b->data = grown;
   b->cap = cap;
}

static void dj_put(dj_buf *b, const char *s, size_t len)
{
   dj_reserve(b, len);
   memcpy(b->data + b->len, s, len);
   b->len += len;
   b->data[b->len] = 0;
}

static void dj_putc(dj_buf *b, char c)
{
   dj_put(b, &c, 1);
}

// Emits the comma that separates a value from the previous one, if needed.
static void dj_sep(dj_buf *b)
{
   if (b->after_key)
   {
      b->after_key = 0;
      return;
   }
   if (b->depth > 0)
   {
      if (!b->first[b->depth])
         dj_putc(b, ',');
      b->first[b->depth] = 0;
   }
}

static void dj_open(dj_buf *b, char c)
{
   dj_sep(b);
   dj_putc(b, c);
   if (b->depth < DJ_MAX_DEPTH - 1)
      b->depth++;
   b->first[b->depth] = 1;
}

static void dj_close(dj_buf *b, char c)
{
   dj_putc(b, c);
   if (b->depth > 0)
      b->depth--;
}

void dj_object_begin(dj_buf *b) { dj_open(b, '{'); }
void dj_object_end(dj_buf *b)   { dj_close(b, '}'); }
void dj_array_begin(dj_buf *b)  { dj_open(b, '['); }
void dj_array_end(dj_buf *b)    { dj_close(b, ']'); }

// Length of a valid UTF-8 sequence starting at s, or 0 when invalid.
static size_t dj_utf8_len(const unsigned char *s, size_t avail)
{
   size_t n, i;
   unsigned cp;

   if (s[0] < 0x80)
      return 1;
   if ((s[0] & 0xE0) == 0xC0)      { n = 2; cp = s[0] & 0x1F; }
   else if ((s[0] & 0xF0) == 0xE0) { n = 3; cp = s[0] & 0x0F; }
   else if ((s[0] & 0xF8) == 0xF0) { n = 4; cp = s[0] & 0x07; }
   else return 0;

   if (n > avail)
      return 0;
   for (i = 1; i < n; i++)
   {
      if ((s[i] & 0xC0) != 0x80)
         return 0;
      cp = (cp << 6) | (s[i] & 0x3F);
   }
   if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)))
      return 0;
   if (cp >= 0xD800 && cp <= 0xDFFF)
      return 0;
   return n;
}

void dj_lstring(dj_buf *b, const char *s, size_t len)
{
   const unsigned char *p = (const unsigned char *)s;
   size_t i = 0;

   dj_sep(b);
   dj_putc(b, '"');
   while (i < len)
   {
      unsigned char c = p[i];
      char esc[8];
      size_t n;

      switch (c)
      {
         case '"':  dj_put(b, "\\\"", 2); i++; continue;
         case '\\': dj_put(b, "\\\\", 2); i++; continue;
         case '\n': dj_put(b, "\\n", 2);  i++; continue;
         case '\r': dj_put(b, "\\r", 2);  i++; continue;
         case '\t': dj_put(b, "\\t", 2);  i++; continue;
         default: break;
      }
      if (c < 0x20)
      {
         snprintf(esc, sizeof(esc), "\\u%04x", c);
         dj_put(b, esc, 6);
         i++;
         continue;
      }
      n = dj_utf8_len(p + i, len - i);
      if (n == 0)
      {
         // Not UTF-8: show the byte as the Latin-1 character of the same value.
         snprintf(esc, sizeof(esc), "\\u%04x", c);
         dj_put(b, esc, 6);
         i++;
         continue;
      }
      dj_put(b, s + i, n);
      i += n;
   }
   dj_putc(b, '"');
}

void dj_string(dj_buf *b, const char *s)
{
   if (!s)
   {
      dj_null(b);
      return;
   }
   dj_lstring(b, s, strlen(s));
}

void dj_key(dj_buf *b, const char *key)
{
   dj_sep(b);
   // dj_lstring would add a second separator; write the key directly.
   b->after_key = 1;
   dj_lstring(b, key, strlen(key));
   dj_putc(b, ':');
   b->after_key = 1;
}

void dj_int(dj_buf *b, long long v)
{
   char tmp[32];
   int n = snprintf(tmp, sizeof(tmp), "%lld", v);
   dj_sep(b);
   dj_put(b, tmp, (size_t)n);
}

void dj_bool(dj_buf *b, int v)
{
   dj_sep(b);
   if (v)
      dj_put(b, "true", 4);
   else
      dj_put(b, "false", 5);
}

void dj_null(dj_buf *b)
{
   dj_sep(b);
   dj_put(b, "null", 4);
}

void dj_raw(dj_buf *b, const char *json)
{
   dj_sep(b);
   dj_put(b, json, strlen(json));
}

void dj_text(dj_buf *b, const char *s, size_t len)
{
   dj_put(b, s, len);
}

void dj_kv_string(dj_buf *b, const char *key, const char *s)
{
   dj_key(b, key);
   dj_string(b, s);
}

void dj_kv_int(dj_buf *b, const char *key, long long v)
{
   dj_key(b, key);
   dj_int(b, v);
}

void dj_kv_bool(dj_buf *b, const char *key, int v)
{
   dj_key(b, key);
   dj_bool(b, v);
}
