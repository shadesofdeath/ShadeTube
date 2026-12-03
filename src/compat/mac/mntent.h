#pragma once
// macOS stand-in for glibc's <mntent.h> (see MacCompat.h). macOS has no /etc/fstab or /proc/mounts to read: the
// "offline network folder" check (LocalLibrary's FstabMounts) then finds no mount points, as on a Linux without them.
// TODO: getmntinfo() for the mounted volumes.
#include <stdio.h>

struct mntent {
    char* mnt_fsname;
    char* mnt_dir;
    char* mnt_type;
    char* mnt_opts;
    int mnt_freq;
    int mnt_passno;
};

inline FILE* setmntent(const char*, const char*) { return nullptr; }
inline mntent* getmntent(FILE*) { return nullptr; }
inline int endmntent(FILE*) { return 1; }
