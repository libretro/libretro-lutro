// Debug Adapter Protocol server embedded in the core. See dap.h and doc/dap.md.
//
// Design notes:
//  - Single threaded. Requests are handled once per frame (lutro_dap_poll), every
//    few thousand Lua lines from the debug hook, and continuously while stopped.
//  - A stop blocks inside the Lua line hook (or the error handler) until the client
//    resumes, so the whole frontend is suspended while the game is paused.
//  - The game is presented as a single DAP thread. A stop inside a coroutine shows
//    that coroutine's stack.
//  - Breakpoint paths are matched against chunk names ("@main.lua"), which are the
//    game's PhysFS paths, relative to the game root (sourceRoot on the client side).

#include "dap.h"

#ifdef HAVE_DAP

#include "dap_json.h"
#include "dap_socket.h"
#include "lutro.h"
#include "filesystem.h"

#include <compat/strl.h>
#include <file/file_path.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_JIT
#include "luajit.h"
#endif

#define DAP_DEFAULT_PORT     4711
#define DAP_DEFAULT_HOST     "127.0.0.1"
#define DAP_POLL_LINES       0x0FFF   // poll the socket every 4096 line events
#define DAP_MAX_CHILDREN     5000
#define DAP_MAX_STRING_SHOWN 4096

enum { STEP_NONE, STEP_IN, STEP_OVER, STEP_OUT };
enum { VR_LOCALS = 1, VR_UPVALUES, VR_VALUE };

typedef struct
{
   int id;
   int line;
   int hits;
   char *condition;
   char *hit_condition;
   char *log_message;
} dap_bp;

typedef struct
{
   char *path;    // normalized client path, or NULL
   char *chunk;   // exact chunk name, for sources only reachable by reference
   dap_bp *bps;
   int count;
} dap_bp_file;

typedef struct
{
   int kind;
   int level;     // stack level of the frame the value was found in
   int slot;      // index in the refs table (VR_VALUE)
   int is_env;    // children of an environment table evaluate by bare name
   char *eval;    // expression that evaluates to the value, or NULL
} dap_varref;

static struct
{
   int mode;
   int port;
   char host[128];

   int started;
   int game_started;
   lua_State *L;        // main state
   lua_State *exec_L;   // thread used to run debugger Lua code right now

   dap_socket_t listener;
   dap_socket_t client;
   char *in;
   size_t in_len;
   size_t in_cap;
   int seq;
   int configured;

   // run control
   int stopped;
   int resume;
   lua_State *stop_L;
   int stop_base;
   int step;
   lua_State *step_L;
   int step_depth;
   int pause_requested;
   int entry_pending;
   int terminating;     // the client asked to end the game
   int in_debugger;
   unsigned tick;

   // breakpoints
   dap_bp_file *files;
   int file_count;
   int next_bp_id;
   int break_on_error;
   char source_root[PATH_MAX_LENGTH];
   char default_root[PATH_MAX_LENGTH];
   char cache_source[512];
   int cache_file;      // -2 when the cache is empty, -1 when no file matches
   unsigned char *line_mask;   // line_mask[n] != 0 when some file has a breakpoint on line n
   int line_mask_size;

   // stop state
   dap_varref *refs;
   int ref_count;
   int ref_cap;
   char *exception_text;

   // sources served by reference (chunks without a local file)
   char **sources;
   int source_count;
} dap = {
   .mode = LUTRO_DAP_OFF,
   .port = DAP_DEFAULT_PORT,
   .host = DAP_DEFAULT_HOST,
   .listener = DAP_INVALID_SOCKET,
   .client = DAP_INVALID_SOCKET,
   .cache_file = -2,
};

// registry keys
static char key_refs;
static char key_helpers;
static char key_step_thread;

static const char *helpers_source =
   "local next, type, tostring, sort, pcall, setmetatable = next, type, tostring, table.sort, pcall, setmetatable\n"
   "local H = {}\n"
   "local rank = { number = 1, string = 2, boolean = 3 }\n"
   "local function before(a, b)\n"
   "  local ta, tb = type(a), type(b)\n"
   "  if ta ~= tb then\n"
   "    local ra, rb = rank[ta] or 9, rank[tb] or 9\n"
   "    if ra ~= rb then return ra < rb end\n"
   "    return ta < tb\n"
   "  end\n"
   "  if ta == 'number' or ta == 'string' then return a < b end\n"
   "  if ta == 'boolean' then return (not a) and b end\n"
   "  return tostring(a) < tostring(b)\n"
   "end\n"
   "function H.keys(t)\n"
   "  local keys, n = {}, 0\n"
   "  local k = next(t)\n"
   "  while k ~= nil do n = n + 1; keys[n] = k; k = next(t, k) end\n"
   "  pcall(sort, keys, before)\n"
   "  return keys, n\n"
   "end\n"
   "function H.tostring(v)\n"
   "  local ok, s = pcall(tostring, v)\n"
   "  if ok and type(s) == 'string' then return s end\n"
   "  return type(v)\n"
   "end\n"
   "function H.env(vars, nils, changed, G)\n"
   "  return setmetatable({}, {\n"
   "    __index = function(_, k)\n"
   "      if nils[k] then return nil end\n"
   "      local v = vars[k]\n"
   "      if v ~= nil then return v end\n"
   "      return G[k]\n"
   "    end,\n"
   "    __newindex = function(_, k, v)\n"
   "      if vars[k] ~= nil or nils[k] then\n"
   "        vars[k] = v\n"
   "        if v == nil then nils[k] = true else nils[k] = nil end\n"
   "        changed[k] = true\n"
   "      else\n"
   "        G[k] = v\n"
   "      end\n"
   "    end,\n"
   "  })\n"
   "end\n"
   "return H\n";

static void dap_dispatch_pending(void);
static int dap_read_available(void);
static void dap_rebuild_line_mask(void);

/* ------------------------------------------------------------------------ */
/* small helpers                                                             */

static char *dap_strdup(const char *s)
{
   size_t n;
   char *d;
   if (!s)
      return NULL;
   n = strlen(s);
   d = lutro_malloc(n + 1);
   if (d)
      memcpy(d, s, n + 1);
   return d;
}

static void dap_normalize_path(char *path)
{
   size_t n;
   char *p;
   for (p = path; *p; p++)
      if (*p == '\\')
         *p = '/';
   n = strlen(path);
   while (n > 1 && path[n - 1] == '/')
      path[--n] = 0;
}

static int dap_path_char_eq(char a, char b)
{
#ifdef _WIN32
   return tolower((unsigned char)a) == tolower((unsigned char)b);
#else
   return a == b;
#endif
}

static int dap_path_eq(const char *a, const char *b)
{
   while (*a && *b && dap_path_char_eq(*a, *b))
      a++, b++;
   return *a == 0 && *b == 0;
}

// True when path ends with "/" + rel (or equals rel).
static int dap_path_has_suffix(const char *path, const char *rel)
{
   size_t lp = strlen(path), lr = strlen(rel);
   if (lr == 0 || lr > lp)
      return 0;
   if (lr < lp && path[lp - lr - 1] != '/')
      return 0;
   return dap_path_eq(path + lp - lr, rel);
}

// Strips the leading "@", "./" and "/" from a PhysFS chunk name.
static const char *dap_chunk_rel(const char *source)
{
   if (*source == '@')
      source++;
   while (source[0] == '.' && source[1] == '/')
      source += 2;
   return source;
}

static int dap_chunk_is_absolute(const char *rel)
{
   if (rel[0] == '/')
      return path_is_valid(rel);
#ifdef _WIN32
   if (isalpha((unsigned char)rel[0]) && rel[1] == ':')
      return 1;
#endif
   return 0;
}

static int dap_stack_depth(lua_State *L)
{
   lua_Debug ar;
   int lo = 0, hi = 1;
   // exponential then binary search for the first missing level
   while (lua_getstack(L, hi, &ar))
   {
      lo = hi;
      hi *= 2;
   }
   while (hi - lo > 1)
   {
      int mid = (lo + hi) / 2;
      if (lua_getstack(L, mid, &ar))
         lo = mid;
      else
         hi = mid;
   }
   return lua_getstack(L, 0, &ar) ? hi : 0;
}

// The thread that is running now, safe to use for registry access.
static lua_State *dap_cur_L(void)
{
   if (dap.stop_L)
      return dap.stop_L;
   return dap.exec_L ? dap.exec_L : dap.L;
}

static void dap_push_helper(lua_State *L, const char *name)
{
   lua_pushlightuserdata(L, &key_helpers);
   lua_rawget(L, LUA_REGISTRYINDEX);
   lua_getfield(L, -1, name);
   lua_remove(L, -2);
}

/* ------------------------------------------------------------------------ */
/* transport                                                                 */

static void dap_clear_step(void)
{
   dap.step = STEP_NONE;
   dap.step_L = NULL;
   if (dap.L)
   {
      lua_State *L = dap_cur_L();
      lua_pushlightuserdata(L, &key_step_thread);
      lua_pushnil(L);
      lua_rawset(L, LUA_REGISTRYINDEX);
   }
}

// Closes the client. Breakpoints are kept until the next client connects,
// so code that is iterating them (the hook) stays valid.
static void dap_drop_client(void)
{
   if (dap.client == DAP_INVALID_SOCKET)
      return;
   dap_net_close(dap.client);
   dap.client = DAP_INVALID_SOCKET;
   dap.in_len = 0;
   dap.configured = 0;
   dap.pause_requested = 0;
   dap.break_on_error = 0;
   dap.step = STEP_NONE;
   dap.step_L = NULL;
   if (dap.stopped)
      dap.resume = 1;
   fprintf(stderr, "[lutro] debugger client disconnected\n");
}

static void dap_send_json(const char *json)
{
   char header[64];
   size_t len = strlen(json);
   int n;

   if (dap.client == DAP_INVALID_SOCKET)
      return;
   n = snprintf(header, sizeof(header), "Content-Length: %lu\r\n\r\n", (unsigned long)len);
   if (dap_net_send_all(dap.client, header, (size_t)n) != 0 || dap_net_send_all(dap.client, json, len) != 0)
      dap_drop_client();
}

static void dap_send_response(const dj_value *req, int success, const char *message, const char *body)
{
   dj_buf b;
   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_kv_int(&b, "seq", ++dap.seq);
   dj_kv_string(&b, "type", "response");
   dj_kv_int(&b, "request_seq", (long long)dj_get_number(req, "seq", 0));
   dj_kv_bool(&b, "success", success);
   dj_kv_string(&b, "command", dj_get_string(req, "command", ""));
   if (message)
      dj_kv_string(&b, "message", message);
   if (body)
   {
      dj_key(&b, "body");
      dj_raw(&b, body);
   }
   dj_object_end(&b);
   dap_send_json(dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_send_error(const dj_value *req, const char *message)
{
   dap_send_response(req, 0, message, NULL);
}

static void dap_send_event(const char *event, const char *body)
{
   dj_buf b;
   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_kv_int(&b, "seq", ++dap.seq);
   dj_kv_string(&b, "type", "event");
   dj_kv_string(&b, "event", event);
   if (body)
   {
      dj_key(&b, "body");
      dj_raw(&b, body);
   }
   dj_object_end(&b);
   dap_send_json(dj_buf_str(&b));
   dj_buf_free(&b);
}

void lutro_dap_output(const char *category, const char *text)
{
   dj_buf b;
   if (!dap.started || dap.client == DAP_INVALID_SOCKET || !text)
      return;
   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_kv_string(&b, "category", category);
   dj_kv_string(&b, "output", text);
   dj_object_end(&b);
   dap_send_event("output", dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_output_line(const char *category, const char *text, size_t len)
{
   dj_buf t;
   dj_buf_init(&t);
   dj_text(&t, text, len);
   dj_text(&t, "\n", 1);
   lutro_dap_output(category, dj_buf_str(&t));
   dj_buf_free(&t);
}

// Reads everything available. Returns -1 when the client went away.
static int dap_read_available(void)
{
   char tmp[4096];
   for (;;)
   {
      int n;
      if (dap.client == DAP_INVALID_SOCKET)
         return -1;
      n = dap_net_recv(dap.client, tmp, sizeof(tmp));
      if (n == 0)
         return 0;
      if (n < 0)
      {
         dap_drop_client();
         return -1;
      }
      if (dap.in_len + (size_t)n + 1 > dap.in_cap)
      {
         size_t cap = dap.in_cap ? dap.in_cap : 8192;
         char *grown;
         while (cap < dap.in_len + (size_t)n + 1)
            cap *= 2;
         grown = lutro_realloc(dap.in, cap);
         if (!grown)
         {
            dap_drop_client();
            return -1;
         }
         dap.in = grown;
         dap.in_cap = cap;
      }
      memcpy(dap.in + dap.in_len, tmp, (size_t)n);
      dap.in_len += (size_t)n;
   }
}

// Finds "Content-Length" in the header block, case insensitive.
static long dap_content_length(const char *header, size_t len)
{
   const char *name = "content-length:";
   size_t nlen = strlen(name);
   size_t i, j;
   for (i = 0; i + nlen <= len; i++)
   {
      for (j = 0; j < nlen; j++)
         if (tolower((unsigned char)header[i + j]) != name[j])
            break;
      if (j == nlen && (i == 0 || header[i - 1] == '\n'))
         return strtol(header + i + nlen, NULL, 10);
   }
   return -1;
}

/* ------------------------------------------------------------------------ */
/* value presentation                                                        */

static void dap_push_quoted(lua_State *L, const char *s, size_t len)
{
   luaL_Buffer buf;
   size_t i, shown = len > DAP_MAX_STRING_SHOWN ? DAP_MAX_STRING_SHOWN : len;

   luaL_buffinit(L, &buf);
   luaL_addchar(&buf, '"');
   for (i = 0; i < shown; i++)
   {
      unsigned char c = (unsigned char)s[i];
      switch (c)
      {
         case '"':  luaL_addstring(&buf, "\\\""); break;
         case '\\': luaL_addstring(&buf, "\\\\"); break;
         case '\n': luaL_addstring(&buf, "\\n");  break;
         case '\r': luaL_addstring(&buf, "\\r");  break;
         case '\t': luaL_addstring(&buf, "\\t");  break;
         default:
            if (c < 0x20 || c == 0x7f)
            {
               char esc[8];
               snprintf(esc, sizeof(esc), "\\%d", c);
               luaL_addstring(&buf, esc);
            }
            else
               luaL_addchar(&buf, (char)c);
      }
   }
   luaL_addchar(&buf, '"');
   if (shown < len)
      luaL_addstring(&buf, "...");
   luaL_pushresult(&buf);
}

// Pushes a display string for the value at idx.
static void dap_push_display(lua_State *L, int idx)
{
   idx = idx < 0 ? lua_gettop(L) + idx + 1 : idx;
   switch (lua_type(L, idx))
   {
      case LUA_TNIL:
         lua_pushliteral(L, "nil");
         break;
      case LUA_TBOOLEAN:
         lua_pushstring(L, lua_toboolean(L, idx) ? "true" : "false");
         break;
      case LUA_TNUMBER:
         lua_pushvalue(L, idx);
         lua_tostring(L, -1);
         break;
      case LUA_TSTRING:
      {
         size_t len;
         const char *s = lua_tolstring(L, idx, &len);
         dap_push_quoted(L, s, len);
         break;
      }
      case LUA_TFUNCTION:
      {
         lua_Debug ar;
         lua_pushvalue(L, idx);
         lua_getinfo(L, ">S", &ar);
         if (ar.what && !strcmp(ar.what, "C"))
            lua_pushfstring(L, "function: builtin: %p", lua_topointer(L, idx));
         else
            lua_pushfstring(L, "function: %s:%d", ar.short_src, ar.linedefined);
         break;
      }
      default:
         dap_push_helper(L, "tostring");
         lua_pushvalue(L, idx);
         if (lua_pcall(L, 1, 1, 0) != 0 || !lua_isstring(L, -1))
         {
            lua_pop(L, 1);
            lua_pushstring(L, luaL_typename(L, idx));
         }
         break;
   }
}

static int dap_is_identifier(const char *s, size_t len)
{
   static const char *keywords[] = {
      "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if", "in",
      "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while", NULL
   };
   size_t i;
   int k;

   if (len == 0 || !(isalpha((unsigned char)s[0]) || s[0] == '_'))
      return 0;
   for (i = 1; i < len; i++)
      if (!(isalnum((unsigned char)s[i]) || s[i] == '_'))
         return 0;
   for (k = 0; keywords[k]; k++)
      if (!strcmp(s, keywords[k]))
         return 0;
   return 1;
}

// Pushes the display name of a table key: an identifier as is, otherwise "[key]".
static void dap_push_key_name(lua_State *L, int idx)
{
   idx = idx < 0 ? lua_gettop(L) + idx + 1 : idx;
   if (lua_type(L, idx) == LUA_TSTRING)
   {
      size_t len;
      const char *s = lua_tolstring(L, idx, &len);
      if (dap_is_identifier(s, len))
      {
         lua_pushvalue(L, idx);
         return;
      }
   }
   lua_pushliteral(L, "[");
   dap_push_display(L, idx);
   lua_pushliteral(L, "]");
   lua_concat(L, 3);
}

// Returns a new expression for parent[key], or NULL when there is none.
static char *dap_child_eval(lua_State *L, const char *parent, int is_env, int key_idx)
{
   char *out = NULL;
   int top = lua_gettop(L);
   key_idx = key_idx < 0 ? top + key_idx + 1 : key_idx;

   if (!parent && !is_env)
      return NULL;

   switch (lua_type(L, key_idx))
   {
      case LUA_TSTRING:
      {
         size_t len;
         const char *s = lua_tolstring(L, key_idx, &len);
         if (strlen(s) != len)
            break;
         if (dap_is_identifier(s, len))
         {
            if (is_env)
               lua_pushvalue(L, key_idx);
            else
               lua_pushfstring(L, "%s.%s", parent, s);
         }
         else if (!is_env && len <= DAP_MAX_STRING_SHOWN)
         {
            dap_push_quoted(L, s, len);
            lua_pushfstring(L, "%s[%s]", parent, lua_tostring(L, -1));
         }
         break;
      }
      case LUA_TNUMBER:
      case LUA_TBOOLEAN:
         if (!is_env)
         {
            dap_push_display(L, key_idx);
            lua_pushfstring(L, "%s[%s]", parent, lua_tostring(L, -1));
         }
         break;
      default:
         break;
   }
   if (lua_gettop(L) > top && lua_isstring(L, -1))
      out = dap_strdup(lua_tostring(L, -1));
   lua_settop(L, top);
   return out;
}

static void dap_clear_refs(void)
{
   int i;
   for (i = 0; i < dap.ref_count; i++)
      if (dap.refs[i].eval)
         lutro_free(dap.refs[i].eval);
   dap.ref_count = 0;
   if (dap.L)
   {
      lua_State *L = dap_cur_L();
      lua_pushlightuserdata(L, &key_refs);
      lua_newtable(L);
      lua_rawset(L, LUA_REGISTRYINDEX);
   }
}

// Registers a variables reference. For VR_VALUE the value at idx is kept alive until resume.
static int dap_new_ref(lua_State *L, int kind, int level, int idx, int is_env, const char *eval)
{
   dap_varref *r;

   if (dap.ref_count == dap.ref_cap)
   {
      int cap = dap.ref_cap ? dap.ref_cap * 2 : 64;
      dap_varref *grown = lutro_realloc(dap.refs, sizeof(dap_varref) * (size_t)cap);
      if (!grown)
         return 0;
      dap.refs = grown;
      dap.ref_cap = cap;
   }
   r = &dap.refs[dap.ref_count];
   memset(r, 0, sizeof(*r));
   r->kind = kind;
   r->level = level;
   r->is_env = is_env;
   r->eval = dap_strdup(eval);
   if (kind == VR_VALUE)
   {
      idx = idx < 0 ? lua_gettop(L) + idx + 1 : idx;
      r->slot = dap.ref_count + 1;
      lua_pushlightuserdata(L, &key_refs);
      lua_rawget(L, LUA_REGISTRYINDEX);
      lua_pushvalue(L, idx);
      lua_rawseti(L, -2, r->slot);
      lua_pop(L, 1);
   }
   return ++dap.ref_count;
}

static dap_varref *dap_get_ref(int id)
{
   if (id < 1 || id > dap.ref_count)
      return NULL;
   return &dap.refs[id - 1];
}

// Returns a variables reference for the children of the value at idx, or 0.
static int dap_child_ref(lua_State *L, int idx, int level, const char *eval)
{
   int t = lua_type(L, idx);
   if (t == LUA_TTABLE)
      return dap_new_ref(L, VR_VALUE, level, idx, 0, eval);
   if (t == LUA_TUSERDATA && lua_getmetatable(L, idx))
   {
      lua_pop(L, 1);
      return dap_new_ref(L, VR_VALUE, level, idx, 0, eval);
   }
   return 0;
}

static void dap_write_variable(dj_buf *b, lua_State *L, const char *name, int idx, int level, const char *eval)
{
   idx = idx < 0 ? lua_gettop(L) + idx + 1 : idx;
   dj_object_begin(b);
   dj_kv_string(b, "name", name);
   dap_push_display(L, idx);
   {
      size_t len;
      const char *s = lua_tolstring(L, -1, &len);
      dj_key(b, "value");
      dj_lstring(b, s, len);
   }
   lua_pop(L, 1);
   dj_kv_string(b, "type", luaL_typename(L, idx));
   dj_kv_int(b, "variablesReference", dap_child_ref(L, idx, level, eval));
   if (eval)
      dj_kv_string(b, "evaluateName", eval);
   dj_object_end(b);
}

/* ------------------------------------------------------------------------ */
/* evaluation                                                                */

// Compiles expr as "return <expr>", or as a statement when allowed.
// Pushes the function, or an error message and returns non-zero.
static int dap_compile(lua_State *L, const char *expr, int allow_statement)
{
   size_t len = strlen(expr);
   char *code = lutro_malloc(len + 8);
   int res;

   if (!code)
   {
      lua_pushliteral(L, "out of memory");
      return 1;
   }
   memcpy(code, "return ", 7);
   memcpy(code + 7, expr, len + 1);
   res = luaL_loadbuffer(L, code, len + 7, "=eval");
   lutro_free(code);
   if (res == 0 || !allow_statement)
      return res;

   lua_pop(L, 1);
   return luaL_loadbuffer(L, expr, len, "=eval");
}

// Evaluates expr in the frame at level of L, or in the global environment when
// level < 0 or the frame does not exist. Assignments to locals and upvalues are
// written back. Pushes the results and returns their count, or pushes an error
// message and returns -1.
static int dap_eval(lua_State *L, int level, const char *expr, int allow_statement)
{
   int top = lua_gettop(L);
   int fn = top + 1;
   int has_frame = 0;
   int nres;
   lua_Debug ar;

   lua_checkstack(L, 32);
   if (dap_compile(L, expr, allow_statement))
   {
      lua_replace(L, fn);
      lua_settop(L, fn);
      return -1;
   }

   if (level >= 0 && lua_getstack(L, level, &ar))
   {
      int vars = top + 2, nils = top + 3, changed = top + 4, slots = top + 5, func = top + 6;
      const char *name;
      int i;

      has_frame = 1;
      lua_newtable(L);
      lua_newtable(L);
      lua_newtable(L);
      lua_newtable(L);
      lua_getinfo(L, "f", &ar);

#define DAP_STORE_SLOT(slot_value) do {                       \
         lua_pushstring(L, name);                             \
         lua_pushvalue(L, -2);                                \
         lua_rawset(L, vars);                                 \
         lua_pushstring(L, name);                             \
         if (lua_isnil(L, -2)) lua_pushboolean(L, 1);         \
         else lua_pushnil(L);                                 \
         lua_rawset(L, nils);                                 \
         lua_pushstring(L, name);                             \
         lua_pushinteger(L, (slot_value));                    \
         lua_rawset(L, slots);                                \
         lua_pop(L, 1);                                       \
      } while (0)

      if (!lua_iscfunction(L, func))
         for (i = 1; (name = lua_getupvalue(L, func, i)) != NULL; i++)
            DAP_STORE_SLOT(-i);
      for (i = 1; (name = lua_getlocal(L, &ar, i)) != NULL; i++)
      {
         if (name[0] == '(')
         {
            lua_pop(L, 1);
            continue;
         }
         DAP_STORE_SLOT(i);
      }
#undef DAP_STORE_SLOT

      dap_push_helper(L, "env");
      lua_pushvalue(L, vars);
      lua_pushvalue(L, nils);
      lua_pushvalue(L, changed);
      lua_getfenv(L, func);
      if (!lua_istable(L, -1))
      {
         lua_pop(L, 1);
         lua_pushvalue(L, LUA_GLOBALSINDEX);
      }
      if (lua_pcall(L, 4, 1, 0) != 0)
      {
         lua_replace(L, fn);
         lua_settop(L, fn);
         return -1;
      }
      lua_setfenv(L, fn);
   }

   lua_pushvalue(L, fn);
   if (lua_pcall(L, 0, LUA_MULTRET, 0) != 0)
   {
      if (!lua_isstring(L, -1))
      {
         lua_pop(L, 1);
         lua_pushliteral(L, "error object is not a string");
      }
      lua_replace(L, fn);
      lua_settop(L, fn);
      return -1;
   }

   if (has_frame)
   {
      int vars = top + 2, changed = top + 4, slots = top + 5, func = top + 6;
      int i;
      nres = lua_gettop(L) - func;

      lua_pushnil(L);
      while (lua_next(L, changed))
      {
         int slot;
         lua_pop(L, 1);                  // the "true" value; the key stays for lua_next
         lua_pushvalue(L, -1);
         lua_rawget(L, slots);
         slot = (int)lua_tointeger(L, -1);
         lua_pop(L, 1);
         lua_pushvalue(L, -1);
         lua_rawget(L, vars);
         if (slot > 0 && lua_getstack(L, level, &ar))
            lua_setlocal(L, &ar, slot);
         else if (slot < 0)
            lua_setupvalue(L, func, -slot);
         else
            lua_pop(L, 1);
      }
      for (i = 0; i < 6; i++)
         lua_remove(L, top + 1);
   }
   else
   {
      nres = lua_gettop(L) - fn;
      lua_remove(L, fn);
   }
   return nres;
}

static int dap_eval_truthy(lua_State *L, int level, const char *expr, char **error)
{
   int top = lua_gettop(L);
   int n = dap_eval(L, level, expr, 0);
   int truthy;
   if (n < 0)
   {
      *error = dap_strdup(lua_tostring(L, -1));
      lua_settop(L, top);
      return 1;
   }
   truthy = n > 0 && lua_toboolean(L, top + 1);
   lua_settop(L, top);
   return truthy;
}

static int dap_hit_condition_met(const char *cond, int hits)
{
   int n;
   while (*cond == ' ')
      cond++;
   if (*cond == '%')
   {
      n = atoi(cond + 1);
      return n > 0 && hits % n == 0;
   }
   if (!strncmp(cond, ">=", 2)) return hits >= atoi(cond + 2);
   if (!strncmp(cond, "<=", 2)) return hits <= atoi(cond + 2);
   if (!strncmp(cond, "==", 2)) return hits == atoi(cond + 2);
   if (*cond == '>') return hits > atoi(cond + 1);
   if (*cond == '<') return hits < atoi(cond + 1);
   if (*cond == '=') return hits == atoi(cond + 1);
   return hits == atoi(cond);
}

// Expands {expr} in a logpoint message. "{{" and "}}" are literal braces.
static void dap_log_message(lua_State *L, const char *msg)
{
   dj_buf out;
   const char *p = msg;

   dj_buf_init(&out);
   while (*p)
   {
      if (p[0] == '{' && p[1] == '{')
      {
         dj_text(&out, "{", 1);
         p += 2;
      }
      else if (p[0] == '}' && p[1] == '}')
      {
         dj_text(&out, "}", 1);
         p += 2;
      }
      else if (p[0] == '{')
      {
         const char *end = strchr(p + 1, '}');
         char *expr;
         int top, n;
         if (!end)
         {
            dj_text(&out, p, strlen(p));
            break;
         }
         expr = lutro_malloc((size_t)(end - p));
         memcpy(expr, p + 1, (size_t)(end - p - 1));
         expr[end - p - 1] = 0;
         top = lua_gettop(L);
         n = dap_eval(L, 0, expr, 0);
         if (n < 0)
         {
            dj_text(&out, "<", 1);
            dj_text(&out, lua_tostring(L, -1), strlen(lua_tostring(L, -1)));
            dj_text(&out, ">", 1);
         }
         else
         {
            int i;
            for (i = 1; i <= n; i++)
            {
               size_t len;
               const char *s;
               if (i > 1)
                  dj_text(&out, ", ", 2);
               if (lua_type(L, top + i) == LUA_TSTRING)
                  lua_pushvalue(L, top + i);
               else
                  dap_push_display(L, top + i);
               s = lua_tolstring(L, -1, &len);
               dj_text(&out, s, len);
               lua_pop(L, 1);
            }
            if (n == 0)
               dj_text(&out, "nil", 3);
         }
         lua_settop(L, top);
         lutro_free(expr);
         p = end + 1;
      }
      else
      {
         dj_text(&out, p, 1);
         p++;
      }
   }
   dap_output_line("console", dj_buf_str(&out), out.len);
   dj_buf_free(&out);
}

/* ------------------------------------------------------------------------ */
/* breakpoints                                                               */

static void dap_free_file_bps(dap_bp_file *f)
{
   int i;
   for (i = 0; i < f->count; i++)
   {
      if (f->bps[i].condition)     lutro_free(f->bps[i].condition);
      if (f->bps[i].hit_condition) lutro_free(f->bps[i].hit_condition);
      if (f->bps[i].log_message)   lutro_free(f->bps[i].log_message);
   }
   if (f->bps)
      lutro_free(f->bps);
   f->bps = NULL;
   f->count = 0;
}

static void dap_clear_breakpoints(void)
{
   int i;
   for (i = 0; i < dap.file_count; i++)
   {
      dap_free_file_bps(&dap.files[i]);
      if (dap.files[i].path)  lutro_free(dap.files[i].path);
      if (dap.files[i].chunk) lutro_free(dap.files[i].chunk);
   }
   if (dap.files)
      lutro_free(dap.files);
   dap.files = NULL;
   dap.file_count = 0;
   dap_rebuild_line_mask();
}

// Rebuilds the set of lines that have a breakpoint in any file, so the hook
// can skip most lines without looking up their source.
static void dap_rebuild_line_mask(void)
{
   int i, j, max = 0;

   dap.cache_file = -2;
   for (i = 0; i < dap.file_count; i++)
      for (j = 0; j < dap.files[i].count; j++)
         if (dap.files[i].bps[j].line > max)
            max = dap.files[i].bps[j].line;

   if (dap.line_mask)
      lutro_free(dap.line_mask);
   dap.line_mask = NULL;
   dap.line_mask_size = 0;
   if (max <= 0)
      return;

   dap.line_mask = lutro_calloc((size_t)max + 1, 1);
   if (!dap.line_mask)
      return;
   dap.line_mask_size = max + 1;
   for (i = 0; i < dap.file_count; i++)
      for (j = 0; j < dap.files[i].count; j++)
         if (dap.files[i].bps[j].line > 0)
            dap.line_mask[dap.files[i].bps[j].line] = 1;
}

static int dap_file_matches(const dap_bp_file *f, const char *source)
{
   const char *rel;

   if (f->count == 0)
      return 0;
   if (f->chunk)
      return !strcmp(f->chunk, source);
   if (!f->path || source[0] != '@')
      return 0;

   rel = dap_chunk_rel(source);
   if (dap_chunk_is_absolute(rel))
   {
      char tmp[PATH_MAX_LENGTH];
      strlcpy(tmp, rel, sizeof(tmp));
      dap_normalize_path(tmp);
      return dap_path_eq(f->path, tmp);
   }
   while (*rel == '/')
      rel++;

   if (dap.source_root[0])
   {
      size_t lr = strlen(dap.source_root);
      if (strlen(f->path) > lr && f->path[lr] == '/' && !strncmp(f->path, dap.source_root, lr))
         return dap_path_eq(f->path + lr + 1, rel);
   }
   return dap_path_has_suffix(f->path, rel);
}

static int dap_find_file_for_source(const char *source)
{
   int i;
   if (dap.cache_file != -2 && !strcmp(dap.cache_source, source))
      return dap.cache_file;

   dap.cache_file = -1;
   for (i = 0; i < dap.file_count; i++)
      if (dap_file_matches(&dap.files[i], source))
      {
         dap.cache_file = i;
         break;
      }
   if (strlen(source) < sizeof(dap.cache_source))
      strlcpy(dap.cache_source, source, sizeof(dap.cache_source));
   else
   {
      int found = dap.cache_file;
      dap.cache_file = -2;
      return found;
   }
   return dap.cache_file;
}

/* ------------------------------------------------------------------------ */
/* sources                                                                   */

static int dap_source_ref(const char *chunk)
{
   int i;
   char **grown;
   for (i = 0; i < dap.source_count; i++)
      if (!strcmp(dap.sources[i], chunk))
         return i + 1;
   grown = lutro_realloc(dap.sources, sizeof(char *) * (size_t)(dap.source_count + 1));
   if (!grown)
      return 0;
   dap.sources = grown;
   dap.sources[dap.source_count++] = dap_strdup(chunk);
   return dap.source_count;
}

// Writes a DAP Source object for a chunk name. Returns 0 when there is no source.
static int dap_write_source(dj_buf *b, const char *source)
{
   if (source[0] == '=')
      return 0;

   if (source[0] == '@')
   {
      const char *rel = dap_chunk_rel(source);
      char path[PATH_MAX_LENGTH * 2];

      if (dap_chunk_is_absolute(rel))
         strlcpy(path, rel, sizeof(path));
      else if (dap.source_root[0])
      {
         while (*rel == '/')
            rel++;
         snprintf(path, sizeof(path), "%s/%s", dap.source_root, rel);
      }
      else
         path[0] = 0;

      dj_key(b, "source");
      dj_object_begin(b);
      dj_kv_string(b, "name", path_basename(rel));
      if (path[0])
      {
         dap_normalize_path(path);
         dj_kv_string(b, "path", path);
      }
      else
      {
         dj_kv_int(b, "sourceReference", dap_source_ref(source));
         dj_kv_string(b, "origin", "game archive");
      }
      dj_object_end(b);
      return 1;
   }

   // a chunk loaded from a string: serve the string itself
   dj_key(b, "source");
   dj_object_begin(b);
   dj_kv_string(b, "name", "[string]");
   dj_kv_int(b, "sourceReference", dap_source_ref(source));
   dj_object_end(b);
   return 1;
}

/* ------------------------------------------------------------------------ */
/* stopping                                                                  */

static void dap_enter_stop(lua_State *L, int base, const char *reason, const char *text, int bp_id)
{
   dj_buf b;
   lua_State *prev_exec = dap.exec_L;

   if (dap.client == DAP_INVALID_SOCKET)
      return;

   dap.stopped = 1;
   dap.resume = 0;
   dap.stop_L = L;
   dap.stop_base = base;
   dap.pause_requested = 0;
   dap_clear_step();
   dap_clear_refs();

   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_kv_string(&b, "reason", reason);
   dj_kv_int(&b, "threadId", 1);
   dj_kv_bool(&b, "allThreadsStopped", 1);
   if (text)
   {
      dj_kv_string(&b, "description", !strcmp(reason, "exception") ? "Lua error" : text);
      dj_kv_string(&b, "text", text);
   }
   if (bp_id)
   {
      dj_key(&b, "hitBreakpointIds");
      dj_array_begin(&b);
      dj_int(&b, bp_id);
      dj_array_end(&b);
   }
   dj_object_end(&b);
   dap_send_event("stopped", dj_buf_str(&b));
   dj_buf_free(&b);

   dap.in_debugger++;
   dap.exec_L = L;
   while (!dap.resume && dap.client != DAP_INVALID_SOCKET)
   {
      int r = dap_net_wait_readable(dap.client, 250);
      if (r < 0)
      {
         dap_drop_client();
         break;
      }
      if (r > 0 && dap_read_available() == 0)
         dap_dispatch_pending();
   }
   dap.exec_L = prev_exec;
   dap.in_debugger--;

   dap_clear_refs();
   dap.stopped = 0;
   dap.stop_L = NULL;
   if (dap.exception_text)
   {
      lutro_free(dap.exception_text);
      dap.exception_text = NULL;
   }
}

static void dap_start_step(int kind)
{
   dap.step = kind;
   dap.step_L = dap.stop_L;
   dap.step_depth = dap_stack_depth(dap.stop_L) - dap.stop_base;
   // keep the thread alive while stepping
   lua_pushlightuserdata(dap.stop_L, &key_step_thread);
   lua_pushthread(dap.stop_L);
   lua_rawset(dap.stop_L, LUA_REGISTRYINDEX);
   dap.resume = 1;
}

// Decides whether a line event ends the current step.
static int dap_step_done(lua_State *L)
{
   lua_Debug tmp;
   if (dap.step == STEP_IN)
      return 1;
   if (L != dap.step_L)
   {
      // Another coroutine. Only stop there when the stepping one has
      // yielded or finished, so stepping over a resume() skips its body.
      return lua_status(dap.step_L) == LUA_YIELD || !lua_getstack(dap.step_L, 0, &tmp);
   }
   if (dap.step == STEP_OVER)
      return dap_stack_depth(L) <= dap.step_depth;
   return dap_stack_depth(L) < dap.step_depth;
}

static void dap_hook(lua_State *L, lua_Debug *ar)
{
   int fi, i;

   if (dap.in_debugger || ar->event != LUA_HOOKLINE || dap.client == DAP_INVALID_SOCKET)
      return;

   if (((++dap.tick) & DAP_POLL_LINES) == 0)
   {
      lua_State *prev = dap.exec_L;
      dap.exec_L = L;
      if (dap_read_available() == 0)
         dap_dispatch_pending();
      dap.exec_L = prev;
      if (dap.client == DAP_INVALID_SOCKET)
         return;
   }

   if (dap.pause_requested)
   {
      const char *reason = dap.entry_pending ? "entry" : "pause";
      dap.entry_pending = 0;
      dap_enter_stop(L, 0, reason, NULL, 0);
      return;
   }

   if (dap.step != STEP_NONE && dap_step_done(L))
   {
      dap_enter_stop(L, 0, "step", NULL, 0);
      return;
   }

   if (ar->currentline <= 0 || ar->currentline >= dap.line_mask_size || !dap.line_mask[ar->currentline])
      return;

   lua_getinfo(L, "S", ar);
   fi = dap_find_file_for_source(ar->source);
   if (fi < 0)
      return;

   for (i = 0; i < dap.files[fi].count; i++)
   {
      dap_bp *bp = &dap.files[fi].bps[i];
      int id;

      if (bp->line != ar->currentline)
         continue;

      if (bp->condition && *bp->condition)
      {
         char *error = NULL;
         int ok;
         dap.in_debugger++;
         ok = dap_eval_truthy(L, 0, bp->condition, &error);
         dap.in_debugger--;
         if (error)
         {
            char msg[512];
            snprintf(msg, sizeof(msg), "breakpoint condition error: %s", error);
            lutro_free(error);
            dap_output_line("stderr", msg, strlen(msg));
            if (dap.client == DAP_INVALID_SOCKET)
               return;
            dap_enter_stop(L, 0, "breakpoint", msg, bp->id);
            return;
         }
         if (!ok)
            continue;
      }

      bp->hits++;
      if (bp->hit_condition && *bp->hit_condition && !dap_hit_condition_met(bp->hit_condition, bp->hits))
         continue;

      if (bp->log_message)
      {
         dap.in_debugger++;
         dap_log_message(L, bp->log_message);
         dap.in_debugger--;
         if (dap.client == DAP_INVALID_SOCKET)
            return;
         continue;
      }

      id = bp->id;   // the array may change while stopped
      dap_enter_stop(L, 0, "breakpoint", NULL, id);
      return;
   }
}

/* ------------------------------------------------------------------------ */
/* requests                                                                  */

static const dj_value *dap_args(const dj_value *req)
{
   return dj_get(req, "arguments");
}

static void dap_handle_initialize(const dj_value *req)
{
   dj_buf b;
   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_kv_bool(&b, "supportsConfigurationDoneRequest", 1);
   dj_kv_bool(&b, "supportsConditionalBreakpoints", 1);
   dj_kv_bool(&b, "supportsHitConditionalBreakpoints", 1);
   dj_kv_bool(&b, "supportsLogPoints", 1);
   dj_kv_bool(&b, "supportsEvaluateForHovers", 1);
   dj_kv_bool(&b, "supportsSetVariable", 1);
   dj_kv_bool(&b, "supportsTerminateRequest", 1);
   dj_kv_bool(&b, "supportsExceptionInfoRequest", 1);
   dj_key(&b, "exceptionBreakpointFilters");
   dj_array_begin(&b);
   dj_object_begin(&b);
   dj_kv_string(&b, "filter", "error");
   dj_kv_string(&b, "label", "Lua errors");
   dj_kv_string(&b, "description", "Stop when a Lua error reaches the core (update, draw, load, callbacks).");
   dj_kv_bool(&b, "default", 1);
   dj_object_end(&b);
   dj_array_end(&b);
   dj_object_end(&b);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
   dap_send_event("initialized", NULL);
}

static void dap_handle_attach(const dj_value *req)
{
   const dj_value *args = dap_args(req);
   const char *root = dj_get_string(args, "sourceRoot", NULL);

   if (root && *root)
   {
      strlcpy(dap.source_root, root, sizeof(dap.source_root));
      dap_normalize_path(dap.source_root);
   }
   else
      strlcpy(dap.source_root, dap.default_root, sizeof(dap.source_root));
   dap.cache_file = -2;

   if (dj_get_bool(args, "stopOnEntry", 0) && !dap.game_started)
   {
      dap.pause_requested = 1;
      dap.entry_pending = 1;
   }

   dap_send_response(req, 1, NULL, NULL);
   if (!dap.source_root[0])
      lutro_dap_output("console", "lutro: the game is an archive; set \"sourceRoot\" to its unpacked folder to debug local files.\n");
}

static void dap_handle_set_breakpoints(const dj_value *req)
{
   const dj_value *args = dap_args(req);
   const dj_value *source = dj_get(args, "source");
   const dj_value *list = dj_get(args, "breakpoints");
   const char *path = dj_get_string(source, "path", NULL);
   int ref = (int)dj_get_number(source, "sourceReference", 0);
   char norm[PATH_MAX_LENGTH];
   const char *chunk = NULL;
   dap_bp_file *f = NULL;
   const dj_value *it;
   dj_buf b;
   int i, count = 0;

   if (ref > 0 && ref <= dap.source_count)
      chunk = dap.sources[ref - 1];
   else if (path)
   {
      strlcpy(norm, path, sizeof(norm));
      dap_normalize_path(norm);
   }
   else
   {
      dap_send_error(req, "breakpoint source has no path");
      return;
   }

   for (i = 0; i < dap.file_count; i++)
   {
      dap_bp_file *cand = &dap.files[i];
      if ((chunk && cand->chunk && !strcmp(cand->chunk, chunk)) ||
          (!chunk && cand->path && dap_path_eq(cand->path, norm)))
      {
         f = cand;
         break;
      }
   }
   if (!f)
   {
      dap_bp_file *grown = lutro_realloc(dap.files, sizeof(dap_bp_file) * (size_t)(dap.file_count + 1));
      if (!grown)
      {
         dap_send_error(req, "out of memory");
         return;
      }
      dap.files = grown;
      f = &dap.files[dap.file_count++];
      memset(f, 0, sizeof(*f));
      if (chunk)
         f->chunk = dap_strdup(chunk);
      else
         f->path = dap_strdup(norm);
   }

   dap_free_file_bps(f);
   for (it = list && list->type == DJ_ARRAY ? list->child : NULL; it; it = it->next)
      count++;
   if (count)
   {
      f->bps = lutro_calloc((size_t)count, sizeof(dap_bp));
      if (!f->bps)
         count = 0;
   }

   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_key(&b, "breakpoints");
   dj_array_begin(&b);
   for (it = count ? list->child : NULL; it; it = it->next)
   {
      dap_bp *bp = &f->bps[f->count++];
      const char *s;
      bp->id = ++dap.next_bp_id;
      bp->line = (int)dj_get_number(it, "line", 0);
      if ((s = dj_get_string(it, "condition", NULL)) && *s)
         bp->condition = dap_strdup(s);
      if ((s = dj_get_string(it, "hitCondition", NULL)) && *s)
         bp->hit_condition = dap_strdup(s);
      if ((s = dj_get_string(it, "logMessage", NULL)) && *s)
         bp->log_message = dap_strdup(s);

      dj_object_begin(&b);
      dj_kv_int(&b, "id", bp->id);
      dj_kv_bool(&b, "verified", 1);
      dj_kv_int(&b, "line", bp->line);
      dj_object_end(&b);
   }
   dj_array_end(&b);
   dj_object_end(&b);
   dap_rebuild_line_mask();

   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_handle_set_exception_breakpoints(const dj_value *req)
{
   const dj_value *filters = dj_get(dap_args(req), "filters");
   const dj_value *it;
   dap.break_on_error = 0;
   for (it = filters && filters->type == DJ_ARRAY ? filters->child : NULL; it; it = it->next)
      if (it->type == DJ_STRING && !strcmp(it->string, "error"))
         dap.break_on_error = 1;
   dap_send_response(req, 1, NULL, NULL);
}

static void dap_handle_threads(const dj_value *req)
{
   dap_send_response(req, 1, NULL, "{\"threads\":[{\"id\":1,\"name\":\"main\"}]}");
}

static const char *dap_callback_name(lua_State *L, lua_Debug *ar, char *buf, size_t size);

static void dap_handle_stack_trace(const dj_value *req)
{
   const dj_value *args = dap_args(req);
   int start = (int)dj_get_number(args, "startFrame", 0);
   int levels = (int)dj_get_number(args, "levels", 0);
   lua_State *L = dap.stop_L;
   lua_Debug ar;
   dj_buf b;
   int i, total;

   if (!dap.stopped)
   {
      dap_send_error(req, "not stopped");
      return;
   }
   if (start < 0)
      start = 0;
   if (levels <= 0)
      levels = 1000;
   total = dap_stack_depth(L) - dap.stop_base;

   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_key(&b, "stackFrames");
   dj_array_begin(&b);
   for (i = start; i < start + levels && lua_getstack(L, dap.stop_base + i, &ar); i++)
   {
      const char *name;
      char fallback[256];
      int is_c;

      lua_getinfo(L, "Sln", &ar);
      is_c = ar.what && !strcmp(ar.what, "C");
      if (ar.name)
         name = ar.name;
      else if (ar.what && !strcmp(ar.what, "main"))
         name = "main chunk";
      else if (is_c)
         name = "[C]";
      else
         name = dap_callback_name(L, &ar, fallback, sizeof(fallback));

      dj_object_begin(&b);
      dj_kv_int(&b, "id", i + 1);
      dj_kv_string(&b, "name", name);
      if (!is_c)
         dap_write_source(&b, ar.source);
      else
         dj_kv_string(&b, "presentationHint", "subtle");
      dj_kv_int(&b, "line", ar.currentline > 0 ? ar.currentline : 0);
      dj_kv_int(&b, "column", is_c ? 0 : 1);
      dj_object_end(&b);
   }
   dj_array_end(&b);
   dj_kv_int(&b, "totalFrames", total);
   dj_object_end(&b);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

// Names a function the core called directly (lutro.update, lutro.draw, ...),
// which Lua 5.1 cannot name. Falls back to "file:line".
static const char *dap_callback_name(lua_State *L, lua_Debug *ar, char *buf, size_t size)
{
   lua_getinfo(L, "f", ar);
   lua_getglobal(L, "lutro");
   if (lua_istable(L, -1))
   {
      lua_pushnil(L);
      while (lua_next(L, -2))
      {
         if (lua_rawequal(L, -1, -4) && lua_type(L, -2) == LUA_TSTRING)
         {
            snprintf(buf, size, "lutro.%s", lua_tostring(L, -2));
            lua_pop(L, 4);
            return buf;
         }
         lua_pop(L, 1);
      }
   }
   lua_pop(L, 2);
   snprintf(buf, size, "%s:%d", ar->short_src, ar->linedefined);
   return buf;
}

static int dap_frame_level(const dj_value *args, const char *key, int *level)
{
   lua_Debug ar;
   int id = (int)dj_get_number(args, key, 0);
   if (id < 1)
      return 0;
   *level = dap.stop_base + id - 1;
   return lua_getstack(dap.stop_L, *level, &ar);
}

static void dap_handle_scopes(const dj_value *req)
{
   lua_State *L = dap.stop_L;
   int level, locals, upvalues, globals;
   lua_Debug ar;
   dj_buf b;

   if (!dap.stopped || !dap_frame_level(dap_args(req), "frameId", &level))
   {
      dap_send_error(req, "invalid frame");
      return;
   }

   locals = dap_new_ref(L, VR_LOCALS, level, 0, 0, NULL);
   upvalues = dap_new_ref(L, VR_UPVALUES, level, 0, 0, NULL);

   lua_getstack(L, level, &ar);
   lua_getinfo(L, "f", &ar);
   lua_getfenv(L, -1);
   if (!lua_istable(L, -1))
   {
      lua_pop(L, 1);
      lua_pushvalue(L, LUA_GLOBALSINDEX);
   }
   globals = dap_new_ref(L, VR_VALUE, level, -1, 1, NULL);
   lua_pop(L, 2);

   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_key(&b, "scopes");
   dj_array_begin(&b);

   dj_object_begin(&b);
   dj_kv_string(&b, "name", "Locals");
   dj_kv_string(&b, "presentationHint", "locals");
   dj_kv_int(&b, "variablesReference", locals);
   dj_kv_bool(&b, "expensive", 0);
   dj_object_end(&b);

   dj_object_begin(&b);
   dj_kv_string(&b, "name", "Upvalues");
   dj_kv_int(&b, "variablesReference", upvalues);
   dj_kv_bool(&b, "expensive", 0);
   dj_object_end(&b);

   dj_object_begin(&b);
   dj_kv_string(&b, "name", "Globals");
   dj_kv_int(&b, "variablesReference", globals);
   dj_kv_bool(&b, "expensive", 1);
   dj_object_end(&b);

   dj_array_end(&b);
   dj_object_end(&b);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

// Pushes the value kept for a VR_VALUE reference.
static void dap_push_ref_value(lua_State *L, const dap_varref *ref)
{
   lua_pushlightuserdata(L, &key_refs);
   lua_rawget(L, LUA_REGISTRYINDEX);
   lua_rawgeti(L, -1, ref->slot);
   lua_remove(L, -2);
}

static void dap_handle_variables(const dj_value *req)
{
   lua_State *L = dap.stop_L;
   const dap_varref *found = dap_get_ref((int)dj_get_number(dap_args(req), "variablesReference", 0));
   dap_varref ref;
   int top, i;
   lua_Debug ar;
   dj_buf b;

   if (!dap.stopped || !found)
   {
      dap_send_error(req, "invalid variables reference");
      return;
   }
   ref = *found;   // dap.refs may move as children get references
   top = lua_gettop(L);
   lua_checkstack(L, 32);

   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_key(&b, "variables");
   dj_array_begin(&b);

   if (ref.kind == VR_LOCALS && lua_getstack(L, ref.level, &ar))
   {
      const char *name;
      for (i = 1; (name = lua_getlocal(L, &ar, i)) != NULL; i++)
      {
         if (name[0] != '(')
            dap_write_variable(&b, L, name, -1, ref.level, name);
         lua_pop(L, 1);
      }
   }
   else if (ref.kind == VR_UPVALUES && lua_getstack(L, ref.level, &ar))
   {
      const char *name;
      lua_getinfo(L, "f", &ar);
      if (!lua_iscfunction(L, -1))
         for (i = 1; (name = lua_getupvalue(L, -1, i)) != NULL; i++)
         {
            dap_write_variable(&b, L, name, -1, ref.level, name);
            lua_pop(L, 1);
         }
      lua_pop(L, 1);
   }
   else if (ref.kind == VR_VALUE)
   {
      int obj;
      dap_push_ref_value(L, &ref);
      obj = lua_gettop(L);

      if (lua_istable(L, obj))
      {
         int n, shown;
         dap_push_helper(L, "keys");
         lua_pushvalue(L, obj);
         if (lua_pcall(L, 1, 2, 0) != 0)
         {
            lua_settop(L, top);
            dj_buf_free(&b);
            dap_send_error(req, "cannot list the table");
            return;
         }
         n = (int)lua_tointeger(L, -1);
         lua_pop(L, 1);
         shown = n < DAP_MAX_CHILDREN ? n : DAP_MAX_CHILDREN;
         for (i = 1; i <= shown; i++)
         {
            char *eval;
            lua_rawgeti(L, obj + 1, i);           // key
            lua_pushvalue(L, -1);
            lua_rawget(L, obj);                   // value
            dap_push_key_name(L, -2);             // name
            eval = dap_child_eval(L, ref.eval, ref.is_env, -3);
            dap_write_variable(&b, L, lua_tostring(L, -1), -2, ref.level, eval);
            if (eval)
               lutro_free(eval);
            lua_pop(L, 3);
         }
         if (shown < n)
         {
            char more[64];
            snprintf(more, sizeof(more), "%d more entries not shown", n - shown);
            dj_object_begin(&b);
            dj_kv_string(&b, "name", "...");
            dj_kv_string(&b, "value", more);
            dj_kv_int(&b, "variablesReference", 0);
            dj_object_end(&b);
         }
         lua_pop(L, 1);   // keys
      }

      if ((lua_istable(L, obj) || lua_isuserdata(L, obj)) && lua_getmetatable(L, obj))
      {
         char *eval = NULL;
         if (ref.eval)
         {
            lua_pushfstring(L, "getmetatable(%s)", ref.eval);
            eval = dap_strdup(lua_tostring(L, -1));
            lua_pop(L, 1);
         }
         dap_write_variable(&b, L, "[metatable]", -1, ref.level, eval);
         if (eval)
            lutro_free(eval);
         lua_pop(L, 1);
      }
   }

   lua_settop(L, top);
   dj_array_end(&b);
   dj_object_end(&b);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_write_value_body(dj_buf *b, lua_State *L, int idx, int level, int with_ref, const char *value_key)
{
   size_t len;
   const char *s;
   dap_push_display(L, idx);
   s = lua_tolstring(L, -1, &len);
   dj_key(b, value_key);
   dj_lstring(b, s, len);
   lua_pop(L, 1);
   dj_kv_string(b, "type", luaL_typename(L, idx));
   dj_kv_int(b, "variablesReference", with_ref ? dap_child_ref(L, idx, level, NULL) : 0);
}

static void dap_handle_set_variable(const dj_value *req)
{
   const dj_value *args = dap_args(req);
   const dap_varref *found = dap_get_ref((int)dj_get_number(args, "variablesReference", 0));
   const char *name = dj_get_string(args, "name", "");
   const char *expr = dj_get_string(args, "value", "");
   lua_State *L = dap.stop_L;
   dap_varref ref;
   const char *error = NULL;
   int top, n, value, i;
   lua_Debug ar;

   if (!dap.stopped || !found)
   {
      dap_send_error(req, "invalid variables reference");
      return;
   }
   ref = *found;
   top = lua_gettop(L);
   lua_checkstack(L, 32);

   n = dap_eval(L, ref.level, expr, 0);
   if (n < 0)
   {
      dap_send_error(req, lua_tostring(L, -1));
      lua_settop(L, top);
      return;
   }
   if (n == 0)
      lua_pushnil(L);
   lua_settop(L, top + 1);
   value = top + 1;

   if (ref.kind == VR_LOCALS && lua_getstack(L, ref.level, &ar))
   {
      const char *local;
      int slot = 0;
      for (i = 1; (local = lua_getlocal(L, &ar, i)) != NULL; i++)
      {
         if (!strcmp(local, name))
            slot = i;
         lua_pop(L, 1);
      }
      if (slot)
      {
         lua_pushvalue(L, value);
         lua_setlocal(L, &ar, slot);
      }
      else
         error = "no such local";
   }
   else if (ref.kind == VR_UPVALUES && lua_getstack(L, ref.level, &ar))
   {
      const char *up;
      int slot = 0;
      lua_getinfo(L, "f", &ar);
      for (i = 1; (up = lua_getupvalue(L, -1, i)) != NULL; i++)
      {
         if (!strcmp(up, name))
            slot = i;
         lua_pop(L, 1);
      }
      if (slot)
      {
         lua_pushvalue(L, value);
         lua_setupvalue(L, -2, slot);
      }
      else
         error = "no such upvalue";
      lua_pop(L, 1);
   }
   else if (ref.kind == VR_VALUE)
   {
      int obj, keys, count;
      dap_push_ref_value(L, &ref);
      obj = lua_gettop(L);
      error = "no such field";
      if (lua_istable(L, obj))
      {
         dap_push_helper(L, "keys");
         lua_pushvalue(L, obj);
         if (lua_pcall(L, 1, 2, 0) == 0)
         {
            count = (int)lua_tointeger(L, -1);
            lua_pop(L, 1);
            keys = lua_gettop(L);
            for (i = 1; i <= count; i++)
            {
               lua_rawgeti(L, keys, i);
               dap_push_key_name(L, -1);
               if (!strcmp(lua_tostring(L, -1), name))
               {
                  lua_pop(L, 1);
                  lua_pushvalue(L, value);
                  lua_rawset(L, obj);
                  error = NULL;
                  break;
               }
               lua_pop(L, 2);
            }
         }
      }
   }
   else
      error = "invalid frame";

   if (error)
   {
      lua_settop(L, top);
      dap_send_error(req, error);
      return;
   }

   {
      dj_buf b;
      dj_buf_init(&b);
      dj_object_begin(&b);
      dap_write_value_body(&b, L, value, ref.level, 1, "value");
      dj_object_end(&b);
      dap_send_response(req, 1, NULL, dj_buf_str(&b));
      dj_buf_free(&b);
   }
   lua_settop(L, top);
}

static void dap_handle_evaluate(const dj_value *req)
{
   const dj_value *args = dap_args(req);
   const char *expr = dj_get_string(args, "expression", "");
   const char *context = dj_get_string(args, "context", "repl");
   lua_State *L;
   int level = -1, top, n;
   dj_buf b;

   if (dap.stopped)
   {
      L = dap.stop_L;
      if (!dj_get(args, "frameId") || !dap_frame_level(args, "frameId", &level))
         level = dap.stop_base;
   }
   else
      L = dap.exec_L ? dap.exec_L : dap.L;

   top = lua_gettop(L);
   n = dap_eval(L, level, expr, !strcmp(context, "repl"));
   if (n < 0)
   {
      dap_send_error(req, lua_tostring(L, -1));
      lua_settop(L, top);
      return;
   }

   dj_buf_init(&b);
   dj_object_begin(&b);
   if (n == 1)
      dap_write_value_body(&b, L, top + 1, level, dap.stopped, "result");
   else
   {
      dj_buf t;
      int i;
      dj_buf_init(&t);
      for (i = 1; i <= n; i++)
      {
         size_t len;
         const char *s;
         if (i > 1)
            dj_text(&t, ", ", 2);
         dap_push_display(L, top + i);
         s = lua_tolstring(L, -1, &len);
         dj_text(&t, s, len);
         lua_pop(L, 1);
      }
      dj_kv_string(&b, "result", dj_buf_str(&t));
      dj_buf_free(&t);
      dj_kv_int(&b, "variablesReference", 0);
   }
   dj_object_end(&b);
   lua_settop(L, top);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_handle_source(const dj_value *req)
{
   const dj_value *args = dap_args(req);
   int ref = (int)dj_get_number(args, "sourceReference", 0);
   const dj_value *source;
   dj_buf b;
   char *content = NULL;
   const char *chunk;

   if (ref <= 0 && (source = dj_get(args, "source")))
      ref = (int)dj_get_number(source, "sourceReference", 0);
   if (ref <= 0 || ref > dap.source_count)
   {
      dap_send_error(req, "unknown source");
      return;
   }

   chunk = dap.sources[ref - 1];
   dj_buf_init(&b);
   dj_object_begin(&b);
   if (chunk[0] == '@')
   {
      content = lutro_fs_read(dap_chunk_rel(chunk), NULL);
      dj_kv_string(&b, "content", content ? content : "-- source not available");
      if (content)
         lutro_free(content);
   }
   else
      dj_kv_string(&b, "content", chunk);
   dj_kv_string(&b, "mimeType", "text/x-lua");
   dj_object_end(&b);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_handle_exception_info(const dj_value *req)
{
   dj_buf b;
   dj_buf_init(&b);
   dj_object_begin(&b);
   dj_kv_string(&b, "exceptionId", "error");
   dj_kv_string(&b, "description", dap.exception_text ? dap.exception_text : "");
   dj_kv_string(&b, "breakMode", "always");
   dj_object_end(&b);
   dap_send_response(req, 1, NULL, dj_buf_str(&b));
   dj_buf_free(&b);
}

static void dap_handle_step(const dj_value *req, int kind)
{
   if (!dap.stopped)
   {
      dap_send_error(req, "not stopped");
      return;
   }
   dap_send_response(req, 1, NULL, NULL);
   dap_start_step(kind);
}

static void dap_handle_request(const dj_value *req)
{
   const char *cmd = dj_get_string(req, "command", "");

   if (!strcmp(cmd, "initialize"))
      dap_handle_initialize(req);
   else if (!strcmp(cmd, "attach") || !strcmp(cmd, "launch"))
      dap_handle_attach(req);
   else if (!strcmp(cmd, "setBreakpoints"))
      dap_handle_set_breakpoints(req);
   else if (!strcmp(cmd, "setExceptionBreakpoints"))
      dap_handle_set_exception_breakpoints(req);
   else if (!strcmp(cmd, "setFunctionBreakpoints"))
      dap_send_response(req, 1, NULL, "{\"breakpoints\":[]}");
   else if (!strcmp(cmd, "configurationDone"))
   {
      dap.configured = 1;
      dap_send_response(req, 1, NULL, NULL);
   }
   else if (!strcmp(cmd, "threads"))
      dap_handle_threads(req);
   else if (!strcmp(cmd, "stackTrace"))
      dap_handle_stack_trace(req);
   else if (!strcmp(cmd, "scopes"))
      dap_handle_scopes(req);
   else if (!strcmp(cmd, "variables"))
      dap_handle_variables(req);
   else if (!strcmp(cmd, "setVariable"))
      dap_handle_set_variable(req);
   else if (!strcmp(cmd, "evaluate"))
      dap_handle_evaluate(req);
   else if (!strcmp(cmd, "source"))
      dap_handle_source(req);
   else if (!strcmp(cmd, "exceptionInfo"))
      dap_handle_exception_info(req);
   else if (!strcmp(cmd, "continue"))
   {
      dap_send_response(req, 1, NULL, "{\"allThreadsContinued\":true}");
      dap_clear_step();
      if (dap.stopped)
         dap.resume = 1;
   }
   else if (!strcmp(cmd, "next"))
      dap_handle_step(req, STEP_OVER);
   else if (!strcmp(cmd, "stepIn"))
      dap_handle_step(req, STEP_IN);
   else if (!strcmp(cmd, "stepOut"))
      dap_handle_step(req, STEP_OUT);
   else if (!strcmp(cmd, "pause"))
   {
      if (!dap.stopped)
         dap.pause_requested = 1;
      dap_send_response(req, 1, NULL, NULL);
   }
   else if (!strcmp(cmd, "disconnect"))
   {
      int terminate = dj_get_bool(dap_args(req), "terminateDebuggee", 0);
      dap_send_response(req, 1, NULL, NULL);
      dap_clear_breakpoints();
      dap_drop_client();
      if (terminate)
      {
         dap.terminating = 1;
         lutro_shutdown_game();
      }
   }
   else if (!strcmp(cmd, "terminate"))
   {
      dap_send_response(req, 1, NULL, NULL);
      dap_clear_breakpoints();
      dap_clear_step();
      dap.pause_requested = 0;
      dap.break_on_error = 0;
      if (dap.stopped)
         dap.resume = 1;
      dap.terminating = 1;
      lutro_shutdown_game();
   }
   else
   {
      char msg[128];
      snprintf(msg, sizeof(msg), "unsupported request: %s", cmd);
      dap_send_error(req, msg);
   }
}

static void dap_dispatch_pending(void)
{
   dap.in_debugger++;
   while (dap.client != DAP_INVALID_SOCKET)
   {
      size_t i, header_len = 0;
      long clen;
      dj_value *msg;

      for (i = 0; i + 3 < dap.in_len; i++)
         if (dap.in[i] == '\r' && dap.in[i + 1] == '\n' && dap.in[i + 2] == '\r' && dap.in[i + 3] == '\n')
         {
            header_len = i + 4;
            break;
         }
      if (!header_len)
      {
         if (dap.in_len > 65536)
            dap_drop_client();
         break;
      }

      clen = dap_content_length(dap.in, header_len);
      if (clen < 0)
      {
         dap_drop_client();
         break;
      }
      if (dap.in_len < header_len + (size_t)clen)
         break;

      msg = dj_parse(dap.in + header_len, (size_t)clen);
      memmove(dap.in, dap.in + header_len + clen, dap.in_len - header_len - (size_t)clen);
      dap.in_len -= header_len + (size_t)clen;

      if (msg && !strcmp(dj_get_string(msg, "type", ""), "request"))
         dap_handle_request(msg);
      dj_free(msg);
   }
   dap.in_debugger--;
}

/* ------------------------------------------------------------------------ */
/* public API                                                                */

static int dap_print(lua_State *L)
{
   int n = lua_gettop(L);
   int i, base;
   size_t len;
   const char *s;

   lua_checkstack(L, 2 * n + 4);
   lua_getglobal(L, "tostring");
   base = lua_gettop(L);
   for (i = 1; i <= n; i++)
   {
      if (i > 1)
         lua_pushliteral(L, "\t");
      lua_pushvalue(L, base);
      lua_pushvalue(L, i);
      lua_call(L, 1, 1);
      if (!lua_isstring(L, -1))
         return luaL_error(L, LUA_QL("tostring") " must return a string to " LUA_QL("print"));
   }
   lua_concat(L, lua_gettop(L) - base);
   s = lua_tolstring(L, -1, &len);
   fwrite(s, 1, len, stdout);
   fputc('\n', stdout);
   dap_output_line("stdout", s, len);
   return 0;
}

static void dap_on_connect(dap_socket_t c)
{
   dap.client = c;
   dap.in_len = 0;
   dap.configured = 0;
   dap.break_on_error = 0;
   dap_clear_breakpoints();
   strlcpy(dap.source_root, dap.default_root, sizeof(dap.source_root));
   fprintf(stderr, "[lutro] debugger client connected\n");
}

void lutro_dap_configure(int mode, int port)
{
   const char *env;

   if (dap.started)
      return;

   dap.mode = mode;
   if (port > 0)
      dap.port = port;

   if ((env = getenv("LUTRO_DAP")) && *env)
   {
      if (!strcmp(env, "wait") || !strcmp(env, "2"))
         dap.mode = LUTRO_DAP_WAIT;
      else if (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "disabled"))
         dap.mode = LUTRO_DAP_OFF;
      else
         dap.mode = LUTRO_DAP_ON;
   }
   if ((env = getenv("LUTRO_DAP_PORT")) && atoi(env) > 0)
      dap.port = atoi(env);
   if ((env = getenv("LUTRO_DAP_HOST")) && *env)
      strlcpy(dap.host, env, sizeof(dap.host));
}

void lutro_dap_start(lua_State *L)
{
   if (dap.started || dap.mode == LUTRO_DAP_OFF)
      return;

   if (dap_net_init() != 0)
   {
      fprintf(stderr, "[lutro] debugger: network init failed\n");
      return;
   }
   dap.listener = dap_net_listen(dap.host, dap.port);
   if (dap.listener == DAP_INVALID_SOCKET)
   {
      fprintf(stderr, "[lutro] debugger: cannot listen on %s:%d\n", dap.host, dap.port);
      dap_net_shutdown();
      return;
   }

   dap.L = L;
   dap.exec_L = L;
   dap.cache_file = -2;

   lua_pushlightuserdata(L, &key_refs);
   lua_newtable(L);
   lua_rawset(L, LUA_REGISTRYINDEX);

   lua_pushlightuserdata(L, &key_helpers);
   if (luaL_loadbuffer(L, helpers_source, strlen(helpers_source), "=lutro.dap") != 0 || lua_pcall(L, 0, 1, 0) != 0)
   {
      fprintf(stderr, "[lutro] debugger: %s\n", lua_tostring(L, -1));
      lua_pop(L, 2);
      dap_net_close(dap.listener);
      dap.listener = DAP_INVALID_SOCKET;
      dap_net_shutdown();
      return;
   }
   lua_rawset(L, LUA_REGISTRYINDEX);

   lua_pushcfunction(L, dap_print);
   lua_setglobal(L, "print");

   // Breakpoint paths are relative to the game folder when it is one.
   dap.default_root[0] = 0;
   if (settings.gamedir[0] && path_is_directory(settings.gamedir))
   {
      strlcpy(dap.default_root, settings.gamedir, sizeof(dap.default_root));
      path_resolve_realpath(dap.default_root, sizeof(dap.default_root), false);
      dap_normalize_path(dap.default_root);
   }
   strlcpy(dap.source_root, dap.default_root, sizeof(dap.source_root));

#ifdef HAVE_JIT
   // Line hooks do not fire inside compiled traces.
   luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
#endif
   lua_sethook(L, dap_hook, LUA_MASKLINE, 0);
   dap.started = 1;

   fprintf(stderr, "[lutro] debugger listening on %s:%d\n", dap.host, dap.port);

   if (dap.mode == LUTRO_DAP_WAIT)
   {
      fprintf(stderr, "[lutro] waiting for a debugger to attach...\n");
      while (!dap.configured && !dap.terminating)
      {
         if (dap.client == DAP_INVALID_SOCKET)
         {
            dap_socket_t c = dap_net_accept(dap.listener, 500);
            if (c != DAP_INVALID_SOCKET)
               dap_on_connect(c);
            continue;
         }
         switch (dap_net_wait_readable(dap.client, 250))
         {
            case -1:
               dap_drop_client();
               break;
            case 1:
               if (dap_read_available() == 0)
                  dap_dispatch_pending();
               break;
            default:
               break;
         }
      }
   }
   dap.game_started = 1;
}

void lutro_dap_poll(lua_State *L)
{
   if (!dap.started)
      return;

   if (dap.client == DAP_INVALID_SOCKET)
   {
      dap_socket_t c = dap_net_accept(dap.listener, 0);
      if (c == DAP_INVALID_SOCKET)
         return;
      dap_on_connect(c);
   }

   dap.exec_L = L;
   if (dap_read_available() == 0)
      dap_dispatch_pending();
}

void lutro_dap_on_error(lua_State *L)
{
   const char *trace;
   const char *msg;
   lua_Debug ar;
   int base;

   if (!dap.started || dap.in_debugger || dap.client == DAP_INVALID_SOCKET)
      return;

   trace = lua_tostring(L, -1);
   if (trace)
      dap_output_line("stderr", trace, strlen(trace));

   if (!dap.break_on_error || !dap.configured || dap.client == DAP_INVALID_SOCKET)
      return;

   // Show the stack from the first Lua function, skipping this handler and error().
   for (base = 1; lua_getstack(L, base, &ar); base++)
   {
      lua_getinfo(L, "S", &ar);
      if (strcmp(ar.what, "C"))
         break;
   }
   if (!lua_getstack(L, base, &ar))
      return;

   msg = lua_tostring(L, 1);
   if (dap.exception_text)
      lutro_free(dap.exception_text);
   dap.exception_text = dap_strdup(msg ? msg : "(error object is not a string)");
   {
      // dap_enter_stop frees exception_text on resume; keep a copy for the event.
      char *text = dap_strdup(dap.exception_text);
      dap_enter_stop(L, base, "exception", text, 0);
      lutro_free(text);
   }
}

void lutro_dap_stop(void)
{
   int i;

   if (!dap.started)
      return;

   if (dap.client != DAP_INVALID_SOCKET)
   {
      dap_send_event("terminated", NULL);
      dap_drop_client();
   }
   dap_net_close(dap.listener);
   dap.listener = DAP_INVALID_SOCKET;
   dap_net_shutdown();

   if (dap.L)
      lua_sethook(dap.L, NULL, 0, 0);
   dap_clear_breakpoints();
   dap_clear_refs();
   if (dap.refs)
      lutro_free(dap.refs);
   dap.refs = NULL;
   dap.ref_cap = 0;
   for (i = 0; i < dap.source_count; i++)
      lutro_free(dap.sources[i]);
   if (dap.sources)
      lutro_free(dap.sources);
   dap.sources = NULL;
   dap.source_count = 0;
   if (dap.in)
      lutro_free(dap.in);
   dap.in = NULL;
   dap.in_cap = 0;
   if (dap.exception_text)
      lutro_free(dap.exception_text);
   dap.exception_text = NULL;

   dap.L = NULL;
   dap.exec_L = NULL;
   dap.started = 0;
   dap.game_started = 0;
   dap.terminating = 0;
}

#endif // HAVE_DAP
