// PhysFS platform layer on top of libretro VFS, so that PhysFS builds on every
// platform lutro supports. Lutro is single threaded, mutexes are no-ops.

#define __PHYSICSFS_INTERNAL__
#include "physfs/physfs_internal.h"

#include <file/file_path.h>
#include <streams/file_stream.h>
#include <vfs/vfs_implementation.h>

int __PHYSFS_platformInit(void) { return 1; }
void __PHYSFS_platformDeinit(void) {}
void __PHYSFS_platformDetectAvailableCDs(PHYSFS_StringCallback cb, void *data) {}
char *__PHYSFS_platformCalcBaseDir(const char *argv0) { return __PHYSFS_strdup("/"); }
char *__PHYSFS_platformCalcUserDir(void) { return __PHYSFS_strdup("/"); }
char *__PHYSFS_platformCalcPrefDir(const char *org, const char *app) { return __PHYSFS_strdup("/"); }
void *__PHYSFS_platformGetThreadID(void) { return (void *)1; }
void *__PHYSFS_platformCreateMutex(void) { return (void *)1; }
void __PHYSFS_platformDestroyMutex(void *mutex) {}
int __PHYSFS_platformGrabMutex(void *mutex) { return 1; }
void __PHYSFS_platformReleaseMutex(void *mutex) {}

static void *do_open(const char *filename, unsigned mode)
{
   RFILE *f = filestream_open(filename, mode, RETRO_VFS_FILE_ACCESS_HINT_NONE);
   BAIL_IF(!f, PHYSFS_ERR_NOT_FOUND, NULL);
   return f;
}

void *__PHYSFS_platformOpenRead(const char *filename)
{
   return do_open(filename, RETRO_VFS_FILE_ACCESS_READ);
}

void *__PHYSFS_platformOpenWrite(const char *filename)
{
   return do_open(filename, RETRO_VFS_FILE_ACCESS_WRITE);
}

void *__PHYSFS_platformOpenAppend(const char *filename)
{
   RFILE *f = do_open(filename, RETRO_VFS_FILE_ACCESS_READ_WRITE | RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING);
   if (f)
      filestream_seek(f, 0, RETRO_VFS_SEEK_POSITION_END);
   return f;
}

PHYSFS_sint64 __PHYSFS_platformRead(void *opaque, void *buf, PHYSFS_uint64 len)
{
   return filestream_read((RFILE *)opaque, buf, len);
}

PHYSFS_sint64 __PHYSFS_platformWrite(void *opaque, const void *buf, PHYSFS_uint64 len)
{
   return filestream_write((RFILE *)opaque, buf, len);
}

int __PHYSFS_platformSeek(void *opaque, PHYSFS_uint64 pos)
{
   return filestream_seek((RFILE *)opaque, pos, RETRO_VFS_SEEK_POSITION_START) >= 0;
}

PHYSFS_sint64 __PHYSFS_platformTell(void *opaque)
{
   return filestream_tell((RFILE *)opaque);
}

PHYSFS_sint64 __PHYSFS_platformFileLength(void *opaque)
{
   return filestream_get_size((RFILE *)opaque);
}

int __PHYSFS_platformFlush(void *opaque)
{
   return filestream_flush((RFILE *)opaque) == 0;
}

void __PHYSFS_platformClose(void *opaque)
{
   filestream_close((RFILE *)opaque);
}

int __PHYSFS_platformStat(const char *fn, PHYSFS_Stat *st, const int follow)
{
   int flags = path_stat(fn);

   BAIL_IF(!(flags & RETRO_VFS_STAT_IS_VALID), PHYSFS_ERR_NOT_FOUND, 0);

   memset(st, 0, sizeof(*st));
   st->modtime = st->createtime = st->accesstime = -1;
   if (flags & RETRO_VFS_STAT_IS_DIRECTORY)
      st->filetype = PHYSFS_FILETYPE_DIRECTORY;
   else
   {
      st->filetype = PHYSFS_FILETYPE_REGULAR;
      st->filesize = path_get_size(fn);
   }
   return 1;
}

PHYSFS_EnumerateCallbackResult __PHYSFS_platformEnumerate(const char *dirname,
      PHYSFS_EnumerateCallback callback, const char *origdir, void *callbackdata)
{
   PHYSFS_EnumerateCallbackResult ret = PHYSFS_ENUM_OK;
   libretro_vfs_implementation_dir *dir = retro_vfs_opendir_impl(dirname, true);

   BAIL_IF(!dir, PHYSFS_ERR_NOT_FOUND, PHYSFS_ENUM_ERROR);

   while (ret == PHYSFS_ENUM_OK && retro_vfs_readdir_impl(dir))
   {
      const char *name = retro_vfs_dirent_get_name_impl(dir);
      if (!strcmp(name, ".") || !strcmp(name, ".."))
         continue;
      ret = callback(callbackdata, origdir, name);
      if (ret == PHYSFS_ENUM_ERROR)
         PHYSFS_setErrorCode(PHYSFS_ERR_APP_CALLBACK);
   }

   retro_vfs_closedir_impl(dir);
   return ret;
}

int __PHYSFS_platformMkDir(const char *path)
{
   BAIL_IF(!path_mkdir(path), PHYSFS_ERR_IO, 0);
   return 1;
}

int __PHYSFS_platformDelete(const char *path)
{
   BAIL_IF(filestream_delete(path) != 0, PHYSFS_ERR_IO, 0);
   return 1;
}
