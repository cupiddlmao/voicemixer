#pragma once
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <string>

// Whether a stored path may be loaded as plugin code. A profile, a rack.json or
// any other file that names a plugin library is untrusted input: it can point at
// a shared library someone else placed where they can still replace it, such as
// anything under /tmp, and loading that library runs its code as this user. For
// LADSPA the library's constructors run before the loader even looks for a
// plugin entry point, so the check has to happen before anything is opened.
//
// The file is trusted only when it, and every directory above it once symlinks
// are resolved, is owned by root or the current user and is not writable by
// others. A file the user picks in a dialog is their own choice and does not go
// through this check.
//
// The resolved path is what the caller must load, not the path it passed in.
// A stored spelling can travel through a symlink in a directory its owner can
// write, such as /tmp: the link resolves to somewhere trusted, the check passes,
// and then the owner retargets it before the loader opens the original string.
// Opening the path this function resolved leaves nothing to retarget.
inline std::string trustedPathOf(const char* path){
    char resolved[PATH_MAX];
    if(!path||!::realpath(path,resolved))return {};
    std::string current(resolved);
    for(;;){
        struct stat info;
        if(::stat(current.c_str(),&info)!=0)return {};
        if(info.st_uid!=0&&info.st_uid!=::geteuid())return {};
        if(info.st_mode&S_IWOTH)return {};
        if(current=="/")return resolved;
        const auto slash=current.rfind('/');
        current=slash==0?"/":current.substr(0,slash);
    }
}
inline bool pathIsTrusted(const char* path){return !trustedPathOf(path).empty();}
