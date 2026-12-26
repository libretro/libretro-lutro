#ifndef DAP_JSON_H
#define DAP_JSON_H

// Minimal JSON reader and writer for the debug adapter (dap.c).
// The reader builds a small tree. The writer appends to a growable buffer and
// keeps track of commas, so callers only describe keys and values.

#include <stddef.h>

typedef enum
{
   DJ_NULL,
   DJ_FALSE,
   DJ_TRUE,
   DJ_NUMBER,
   DJ_STRING,
   DJ_ARRAY,
   DJ_OBJECT
} dj_type;

typedef struct dj_value
{
   dj_type type;
   double number;
   char *string;           // DJ_STRING contents, NUL terminated
   char *key;              // member name when the parent is an object
   struct dj_value *child; // first element or member
   struct dj_value *next;  // next sibling
} dj_value;

dj_value *dj_parse(const char *text, size_t len);
void dj_free(dj_value *value);

dj_value *dj_get(const dj_value *object, const char *key);
const char *dj_get_string(const dj_value *object, const char *key, const char *fallback);
double dj_get_number(const dj_value *object, const char *key, double fallback);
int dj_get_bool(const dj_value *object, const char *key, int fallback);

#define DJ_MAX_DEPTH 64

typedef struct
{
   char *data;
   size_t len;
   size_t cap;
   int depth;
   int after_key;
   unsigned char first[DJ_MAX_DEPTH];
} dj_buf;

void dj_buf_init(dj_buf *b);
void dj_buf_free(dj_buf *b);
const char *dj_buf_str(dj_buf *b);   // never NULL

void dj_object_begin(dj_buf *b);
void dj_object_end(dj_buf *b);
void dj_array_begin(dj_buf *b);
void dj_array_end(dj_buf *b);
void dj_key(dj_buf *b, const char *key);

void dj_string(dj_buf *b, const char *s);
void dj_lstring(dj_buf *b, const char *s, size_t len);
void dj_int(dj_buf *b, long long v);
void dj_bool(dj_buf *b, int v);
void dj_null(dj_buf *b);
void dj_raw(dj_buf *b, const char *json);   // an already encoded value
void dj_text(dj_buf *b, const char *s, size_t len); // plain text, no JSON encoding

void dj_kv_string(dj_buf *b, const char *key, const char *s);
void dj_kv_int(dj_buf *b, const char *key, long long v);
void dj_kv_bool(dj_buf *b, const char *key, int v);

#endif // DAP_JSON_H
