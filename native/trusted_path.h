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
inline bool pathIsTrusted(const char* path){
    char resolved[PATH_MAX];
    if(!path||!::realpath(path,resolved))return false;
    std::string current(resolved);
    for(;;){
        struct stat info;
        if(::stat(current.c_str(),&info)!=0)return false;
        if(info.st_uid!=0&&info.st_uid!=::geteuid())return false;
        if(info.st_mode&S_IWOTH)return false;
        if(current=="/")return true;
        const auto slash=current.rfind('/');
        current=slash==0?"/":current.substr(0,slash);
    }
}
