#ifndef _INCL_PHYSFS_PLATFORMS
#define _INCL_PHYSFS_PLATFORMS

#ifndef __PHYSICSFS_INTERNAL__
#error Do not include this header from your applications.
#endif

/*
 * These only define the platforms to determine which files in the platforms
 *  directory should be compiled. For example, technically BeOS can be called
 *  a "unix" system, but since it doesn't use unix.c, we don't define
 *  PHYSFS_PLATFORM_UNIX on that system.
 */

/* lutro: all file access goes through libretro VFS, see physfs_libretro.c */
#define PHYSFS_PLATFORM_LIBRETRO 1
#define PHYSFS_NO_CDROM_SUPPORT 1

/* lutro: only directories and zip archives (.lutro, .love, .zip) */
#define PHYSFS_SUPPORTS_ZIP 1
#define PHYSFS_SUPPORTS_7Z 0
#define PHYSFS_SUPPORTS_GRP 0
#define PHYSFS_SUPPORTS_HOG 0
#define PHYSFS_SUPPORTS_MVL 0
#define PHYSFS_SUPPORTS_WAD 0
#define PHYSFS_SUPPORTS_QPAK 0
#define PHYSFS_SUPPORTS_SLB 0
#define PHYSFS_SUPPORTS_ISO9660 0
#define PHYSFS_SUPPORTS_VDF 0

#endif  /* include-once blocker. */

