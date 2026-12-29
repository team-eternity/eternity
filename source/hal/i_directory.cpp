//
// The Eternity Engine
// Copyright (C) 2025 David Hill et al.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see http://www.gnu.org/licenses/
//
// Additional terms and conditions compatible with the GPLv3 apply. See the
// file COPYING-EE for details.
//
//------------------------------------------------------------------------------
//
// Purpose: Directory manipulation.
// Authors: James Haley, David Hill, Ioan Chera, Max Waine, Joshua T. Woodie
//

#include "i_platform.h"

#include <filesystem>
namespace fs = std::filesystem;

#if EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
#include <locale>
#include <string>
#else
#include <unistd.h>
#endif

#if EE_CURRENT_PLATFORM == EE_PLATFORM_LINUX
#include <algorithm>
#include <unistd.h>
#endif

#include "../z_zone.h"

#include "i_directory.h"

#include "../m_argv.h"
#include "../m_qstr.h"

//
// All this for PATH_MAX
//
#if EE_CURRENT_PLATFORM == EE_PLATFORM_LINUX || EE_CURRENT_PLATFORM == EE_PLATFORM_MACOSX || \
    EE_CURRENT_PLATFORM == EE_PLATFORM_FREEBSD
#include <limits.h>
#elif EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
#include <windows.h>
#endif

//=============================================================================
//
// Global Functions
//

//
// I_CreateDirectory
//
bool I_CreateDirectory(const qstring &path)
{
#if EE_CURRENT_PLATFORM == EE_PLATFORM_LINUX
    if(!mkdir(path.constPtr(), S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH))
        return true;
#endif

    return false;
}

#if EE_CURRENT_PLATFORM == EE_PLATFORM_LINUX
// https://stackoverflow.com/a/74916567
static bool I_isSubpath(const fs::path &path, const fs::path &base)
{
    const auto mismatchPair = std::mismatch(path.begin(), path.end(), base.begin(), base.end());
    return mismatchPair.second == base.end();
}

static fs::path I_getProcessDir()
{
    char rawpath[PATH_MAX + 2] = {};

    int length = readlink("/proc/self/exe", rawpath, PATH_MAX);

    if(length > 0)
    {
        rawpath[length] = 0; // add the missing NUL

        if(access(rawpath, 0) == 0) // sanity check
            return fs::path(rawpath).parent_path();
    }
    // Fallback: argv[0]
    if(myargv && myargv[0])
    {
        rawpath[0] = '\0';
        if(realpath(myargv[0], rawpath))
            return fs::path(rawpath).parent_path();
    }
    // Fail: nothing
    return fs::path();
}

#endif

//
// I_PlatformInstallDirectory
//
const char *I_PlatformInstallDirectory()
{
#ifdef BUILD_FLATPAK
    return "/app/share/eternity/base";
#elif EE_CURRENT_PLATFORM == EE_PLATFORM_LINUX
    struct stat sbuf;

#ifdef EE_INSTALL_PREFIX
    fs::path installPrefix(EE_INSTALL_PREFIX);
    fs::path appDir = I_getProcessDir();
    if(!appDir.empty() && I_isSubpath(appDir, installPrefix / "bin"))
    {
        fs::path basePath = installPrefix / "share" / "eternity" / "base";
        if(!stat(basePath.c_str(), &sbuf) && S_ISDIR(sbuf.st_mode))
            return estrdup(basePath.c_str());
    }
#endif

    // Prefer /usr/local, but fall back to just /usr.
    if(!stat("/usr/local/share/eternity/base", &sbuf) && S_ISDIR(sbuf.st_mode))
        return "/usr/local/share/eternity/base";
    else
        return "/usr/share/eternity/base";
#endif

    return nullptr;
}

//
// Clears all symbolic links from a path (which may be relative) and returns the
// real path in "real"
//
void I_GetRealPath(const char *path, qstring &real)
{
#if EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
    fs::path pathobj(fs::u8path(path));
    pathobj = fs::canonical(pathobj);

    // Has to be converted since fs::value_type is wchar_t on Windows
    std::wstring wpath(pathobj.c_str());
    char        *ret = ecalloc(char *, wpath.length() + 1, 1);
    WideCharToMultiByte(CP_UTF8, 0, wpath.c_str(), -1, ret, static_cast<int>(wpath.length()), nullptr, nullptr);
    real = ret;
    efree(ret);

    // wstring_convert became deprecated and didn't get replaced
    // std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
    // std::string spath(convertor.to_bytes(wpath));
    // real = spath.c_str();

#elif EE_CURRENT_PLATFORM == EE_PLATFORM_LINUX || EE_CURRENT_PLATFORM == EE_PLATFORM_MACOSX || \
    EE_CURRENT_PLATFORM == EE_PLATFORM_FREEBSD

    char result[PATH_MAX + 1];
    if(realpath(path, result))
        real = result;
    else
        real = path; // failure

#else
#warning "Unknown platform; this will merely copy \"path\" to \"real\""
    real = path;
#endif
}

int I_access(const char *path, int mode)
{
#if EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
    fs::path pathObject = fs::u8path(path);
    return _waccess(pathObject.wstring().c_str(), mode);
#else
    return access(path, mode);
#endif
}

FILE *I_fopen(const char *path, const char *mode)
{
#if EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
    fs::path     pathObject = fs::u8path(path);
    std::wstring wmode;
    for(const char *m = mode; *m; ++m)
        wmode.push_back(static_cast<wchar_t>(*m));
    return _wfopen(pathObject.wstring().c_str(), wmode.c_str());
#else
    return fopen(path, mode);
#endif
}

char *I_getenv(const char *name)
{
#if EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
    if(!name)
        return nullptr; // trivial safety
    std::wstring wname;
    wname.resize(strlen(name) * 2);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname.data(), (int)wname.length() + 1);
    wchar_t *wresult = _wgetenv(wname.c_str());
    if(!wresult)
        return nullptr;
    static std::string result;
    result.resize(wcslen(wresult) * 2);
    int n = WideCharToMultiByte(CP_UTF8, 0, wresult, -1, result.data(), (int)result.length() + 1, nullptr, nullptr);
    result.resize(n - 1);
    return result.data();
#else
    return getenv(name);
#endif
}

int I_stat(const char *fileName, struct stat *statobj)
{
#if EE_CURRENT_PLATFORM == EE_PLATFORM_WINDOWS
    fs::path fileNameObject = fs::u8path(fileName);
    return _wstat(fileNameObject.wstring().c_str(), reinterpret_cast<struct _stat *>(statobj));
#else
    return stat(fileName, statobj);
#endif
}

// EOF

