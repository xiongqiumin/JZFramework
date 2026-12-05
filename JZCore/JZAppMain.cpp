#include "JZAppMain.h"

#ifdef _WIN32
#include <windows.h>

#include <shellapi.h>

#include <string>
#include <vector>
#endif

#ifdef _WIN32
namespace {

std::string wideToUtf8(const wchar_t* text)
{
    if (!text || !*text)
        return std::string();
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0)
        return std::string();
    std::string out((size_t)(size - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], size, nullptr, nullptr);
    return out;
}

} // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    int argcWide = 0;
    LPWSTR* argvWide = CommandLineToArgvW(GetCommandLineW(), &argcWide);
    if (!argvWide)
        return 1;

    std::vector<std::string> args;
    args.reserve((size_t)argcWide);
    for (int i = 0; i < argcWide; ++i)
        args.push_back(wideToUtf8(argvWide[i]));
    LocalFree(argvWide);

    std::vector<char*> argv;
    argv.reserve(args.size());
    for (std::string& arg : args)
        argv.push_back(&arg[0]);

    return app_main((int)argv.size(), argv.data());
}
#endif
