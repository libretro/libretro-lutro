#ifndef FILESYSTEM_H
#define FILESYSTEM_H

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include "runtime.h"

void lutro_filesystem_init(void);
void lutro_filesystem_deinit(void);
int lutro_filesystem_preload(lua_State *L);
void lutro_filesystem_set_identity(const char *name);
void *lutro_fs_read(const char *path, size_t *size);
int lutro_fs_loadfile(lua_State *L, const char *path);

int fs_read(lua_State *L);
int fs_write(lua_State *L);
int fs_load(lua_State *L);
int fs_getRequirePath(lua_State *L);
int fs_setRequirePath(lua_State *L);
int fs_exists(lua_State *L);
int fs_setIdentity(lua_State *L);
int fs_isFile(lua_State *L);
int fs_isDirectory(lua_State *L);
int fs_createDirectory(lua_State *L);
int fs_getAppdataDirectory(lua_State *L);
int fs_getWorkingDirectory(lua_State *L);
int fs_getDirectoryItems(lua_State *L);

#endif // FILESYSTEM_H
