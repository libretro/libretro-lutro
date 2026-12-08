#include "filesystem.h"
#include "lutro.h"
#include "lutro_assert.h"

#include <compat/strl.h>
#include <file/file_path.h>
#include <retro_miscellaneous.h>
#include <physfs/physfs.h>

#include <stdlib.h>
#include <string.h>

#define FS_ERROR PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode())

static char require_path[PATH_MAX_LENGTH] = "?.lua;?.luac;?/init.lua";
static int fs_loader(lua_State *L);

int _raw_get_user_writable_dir(lua_State *L)
{
   char* savedir;
   if ((*settings.environ_cb)(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &savedir)) {
      lua_pushstring(L, savedir);
      return 1;
   }

   // in the case that no savedir is available: return nil rather than seeking a fallback.
   return 0;
}

int lutro_filesystem_preload(lua_State *L)
{
   static const luaL_Reg fs_funcs[] =  {
      { "exists",      fs_exists },
      { "read",        fs_read },
      { "write",       fs_write },
      { "setRequirePath", fs_setRequirePath },
      { "getRequirePath", fs_getRequirePath },
      { "load",        fs_load },
      { "setIdentity", fs_setIdentity },
      { "getAppdataDirectory", fs_getAppdataDirectory },
      { "getWorkingDirectory", fs_getWorkingDirectory },
      { "isDirectory", fs_isDirectory },
      { "isFile",      fs_isFile },
      { "createDirectory", fs_createDirectory },
      { "getDirectoryItems", fs_getDirectoryItems },

      // internal helpers for lua-authored functions.
      { "_raw_get_user_writable_dir", _raw_get_user_writable_dir },
      { NULL, NULL }
   };

   lutro_newlib(L, fs_funcs, "filesystem");

   // Find game modules through PhysFS, right after the preload searcher.
   lua_getglobal(L, "package");
   lua_getfield(L, -1, "loaders");
   int i;
   for (i = lua_objlen(L, -1); i >= 2; i--)
   {
      lua_rawgeti(L, -1, i);
      lua_rawseti(L, -2, i + 1);
   }
   lua_pushcfunction(L, fs_loader);
   lua_rawseti(L, -2, 2);
   lua_pop(L, 2);

   // lutro.filesystem._appendTrailingSlash - appends a trailing slash to match behavior of LOVE.
   // Because slash or backslash is platform dependent, this implementation takes the laziest
   // approach: if the incoming path has a trailing backslash then it checks if the OS environment
   // is Windows (WINDIR) and if yes then it doesn't append a trailing slash. It does not attempt
   // to append trialing backslashes. Windows tolerates forward slash and mixed-slash paths well.
   if (1) {
      int ret = luaL_dostring(L, "\
      lutro.filesystem._appendTrailingSlash = function(path)\n\
         if path:sub(-1) == '\\\\' then\n\
            local winDir = os.getenv('WINDIR')\n\
            if winDir ~= nil and winDir ~= '' then\n\
               path = path .. '/'\n\
            end\n\
         end\n\
         if path:sub(-1) ~= '/' then\n\
            path = path .. '/'\n\
         end\n\
         return path\n\
      end");

      if (ret) {
         // don't hard-fail - no need to block apps that might not use the function.
         lutro_errorf("failed to assign lutro.filesystem.getUserDirectory: %s\n", lua_tostring(L, -1));
         lua_pop(L, 1); // pop error message
      }
   }

   // lutro.filesystem.getUserDirectory
   //
   // Returns the writable save directory provided by libretro frontend. The directory
   // may or may not be sandboxed according to a current user, depending on the design
   // and capabilities of the platform OS. Funtion may return nil if the libretro frontend
   // does not provide a writable save directory.
   //
   // implementation notes:
   //  - UserDirectory should always have a trailing slash (as confirmed on Love2D)
   //  - Cache the UserDir to avoid costly re-calculation of env var lookups. UserDir and all env vars
   //    are static for the lifetime of the process.
   //  - https://love2d.org/wiki/love.filesystem.getUserDirectory

   if (1) {
      int ret = luaL_dostring(L, "\
      lutro.filesystem.getUserDirectory = function()\n\
         local savedir = lutro.filesystem._raw_get_user_writable_dir()\n\
         if savedir == nil or savedir == '' then\n\
            return nil\n\
         end\n\
         return lutro.filesystem._appendTrailingSlash(savedir)\n\
      end");

      if (ret) {
         // don't hard-fail - no need to block apps that might not use the function.
         lutro_errorf("failed to assign lutro.filesystem.getUserDirectory: %s\n", lua_tostring(L, -1));
         lua_pop(L, 1); // pop error message
      }
   }

   return 1;
}

void lutro_filesystem_init(void)
{
   PHYSFS_init(NULL);
}

void lutro_filesystem_deinit(void)
{
   PHYSFS_deinit();
}

// Writes go to <savedir>/lutro/<identity>/, which is mounted before the game like in LOVE.
void lutro_filesystem_set_identity(const char *name)
{
   const char *dir = NULL;

   if (strcmp(settings.savedir, settings.gamedir))
      PHYSFS_unmount(settings.savedir);

   strlcpy(settings.identity, name, sizeof(settings.identity));

   if ((*settings.environ_cb)(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) && dir && *dir)
   {
      char base[PATH_MAX_LENGTH];
      fill_pathname_join(base, dir, "lutro", sizeof(base));
      fill_pathname_join(settings.savedir, base, name, sizeof(settings.savedir));
      path_mkdir(settings.savedir);
   }
   else
      strlcpy(settings.savedir, settings.gamedir, sizeof(settings.savedir));

   PHYSFS_setWriteDir(settings.savedir);
   PHYSFS_mount(settings.savedir, "/", 0);
}

void *lutro_fs_read(const char *path, size_t *size)
{
   PHYSFS_File *fp = PHYSFS_openRead(path);
   if (!fp)
      return NULL;

   PHYSFS_sint64 len = PHYSFS_fileLength(fp);
   char *buf = lutro_malloc(len + 1);
   PHYSFS_sint64 n = PHYSFS_readBytes(fp, buf, len);
   PHYSFS_close(fp);

   if (n != len)
   {
      lutro_free(buf);
      return NULL;
   }

   buf[len] = 0;
   if (size)
      *size = len;
   return buf;
}

int lutro_fs_loadfile(lua_State *L, const char *path)
{
   size_t size;
   char *buf = lutro_fs_read(path, &size);
   if (!buf)
   {
      lua_pushfstring(L, "cannot open %s: %s", path, FS_ERROR);
      return LUA_ERRFILE;
   }

   lua_pushfstring(L, "@%s", path);
   int res = luaL_loadbuffer(L, buf, size, lua_tostring(L, -1));
   lua_remove(L, -2);
   lutro_free(buf);
   return res;
}

// package.loaders entry that finds modules through PhysFS using the require path.
static int fs_loader(lua_State *L)
{
   const char *name = luaL_gsub(L, luaL_checkstring(L, 1), ".", "/");
   const char *p = require_path;

   while (*p)
   {
      char pattern[PATH_MAX_LENGTH];
      size_t len = strcspn(p, ";");
      strlcpy(pattern, p, MIN(len + 1, sizeof(pattern)));

      const char *path = luaL_gsub(L, pattern, "?", name);
      int res = lutro_fs_loadfile(L, path);
      if (res == 0)
         return 1;
      if (res != LUA_ERRFILE)
         return lua_error(L);
      lua_pop(L, 2);

      p += len + (p[len] == ';');
   }

   lua_pushfstring(L, "\n\tno file '%s' in the game", name);
   return 1;
}

/**
 * contents, size = lutro.filesystem.read(name, size)
 *
 * https://love2d.org/wiki/love.filesystem.read
 */
int fs_read(lua_State *L)
{
   size_t size;
   char *buf = lutro_fs_read(luaL_checkstring(L, 1), &size);
   if (!buf)
   {
      lua_pushnil(L);
      lua_pushstring(L, FS_ERROR);
      return 2;
   }

   lua_pushlstring(L, buf, size);
   lua_pushnumber(L, size);
   lutro_free(buf);
   return 2;
}

int fs_write(lua_State *L)
{
   size_t size;
   const char *path = luaL_checkstring(L, 1);
   const char *data = luaL_checklstring(L, 2, &size);

   PHYSFS_File *fp = PHYSFS_openWrite(path);
   bool ok = fp && PHYSFS_writeBytes(fp, data, size) == (PHYSFS_sint64)size;
   if (fp)
      PHYSFS_close(fp);

   lua_pushboolean(L, ok);
   if (ok)
      return 1;
   lua_pushstring(L, FS_ERROR);
   return 2;
}

/**
 * lutro.filesystem.setRequirePath
 *
 * @see https://love2d.org/wiki/love.filesystem.setRequirePath
 */
int fs_setRequirePath(lua_State *L)
{
   strlcpy(require_path, luaL_checkstring(L, 1), sizeof(require_path));
   return 0;
}

/**
 * lutro.filesystem.getRequirePath
 *
 * @see https://love2d.org/wiki/love.filesystem.getRequirePath
 */
int fs_getRequirePath(lua_State *L)
{
   lua_pushstring(L, require_path);
   return 1;
}

int fs_load(lua_State *L)
{
   switch (lutro_fs_loadfile(L, luaL_checkstring(L, 1)))
   {
   case LUA_ERRMEM:
      return luaL_error(L, "Memory allocation error: %s\n", lua_tostring(L, -1));
   case LUA_ERRSYNTAX:
      return luaL_error(L, "Syntax error: %s\n", lua_tostring(L, -1));
   case LUA_ERRFILE:
      return lua_error(L);
   default:
      return 1;
   }
}

int fs_exists(lua_State *L)
{
   lua_pushboolean(L, PHYSFS_exists(luaL_checkstring(L, 1)));
   return 1;
}

int fs_setIdentity(lua_State *L)
{
   const char *name = luaL_checkstring(L, 1);

   lutro_filesystem_set_identity(name);

   return 0;
}

/**
 * lutro.filesystem.getAppdataDirectory
 *
 * Retrieves libretro's SYSTEM directory.
 *
 * @see https://love2d.org/wiki/love.filesystem.getAppdataDirectory
 * @see RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY
 */
int fs_getAppdataDirectory(lua_State *L)
{
   char* appdataDir;
   if ((*settings.environ_cb)(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &appdataDir)) {
      lua_pushstring(L, appdataDir);
   }
   else {
      lua_pushstring(L, "");
   }
   return 1;
}


/**
 * lutro.filesystem.getWorkingDirectory
 *
 * Retrieves the process current working directory (cwd or pwd). Lutro always returns the
 * relative directory prefix "./" which is generally interpreted by filesystem APIs as the
 * cwd when used as the prefix to a function. LOVE returns the CWD as an absolute path.
 * Note that the concept of cwd is inherently non-portable and leads to unexpected or surprising
 * behavior for users, and should only be used for local development or debug purposes.
 *
 * @see https://love2d.org/wiki/love.filesystem.getWorkingDirectory
 */
int fs_getWorkingDirectory(lua_State *L)
{
   lua_pushstring(L, "./");
   return 1;
}

int fs_isDirectory(lua_State *L)
{
   PHYSFS_Stat st;
   bool res = PHYSFS_stat(luaL_checkstring(L, 1), &st) && st.filetype == PHYSFS_FILETYPE_DIRECTORY;

   lua_pushboolean(L, res);
   return 1;
}

int fs_isFile(lua_State *L)
{
   PHYSFS_Stat st;
   bool res = PHYSFS_stat(luaL_checkstring(L, 1), &st) && st.filetype == PHYSFS_FILETYPE_REGULAR;

   lua_pushboolean(L, res);
   return 1;
}

int fs_createDirectory(lua_State *L)
{
   lua_pushboolean(L, PHYSFS_mkdir(luaL_checkstring(L, 1)));
   return 1;
}

// Lists the directory across the game and the save directory, like in LOVE.
int fs_getDirectoryItems(lua_State *L)
{
   char **list = PHYSFS_enumerateFiles(luaL_checkstring(L, 1));
   int i;

   lua_newtable(L);
   for (i = 0; list && list[i]; i++)
   {
      lua_pushstring(L, list[i]);
      lua_rawseti(L, -2, i + 1);
   }

   PHYSFS_freeList(list);
   return 1;
}
