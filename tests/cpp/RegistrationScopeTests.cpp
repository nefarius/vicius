#include "RegistrationScope.h"

#include <cstdio>
#include <string>

namespace
{
    int g_failed = 0;

    void Fail(const char* name, const std::string& detail)
    {
        std::fprintf(stderr, "FAIL %s: %s\n", name, detail.c_str());
        ++g_failed;
    }

    void ExpectTrue(const char* name, const bool actual)
    {
        if (!actual)
        {
            Fail(name, "expected true");
        }
    }

    void ExpectFalse(const char* name, const bool actual)
    {
        if (actual)
        {
            Fail(name, "expected false");
        }
    }

    void ExpectEq(const char* name, const std::string_view actual, const std::string_view expected)
    {
        if (actual != expected)
        {
            Fail(name, "expected '" + std::string(expected) + "' got '" + std::string(actual) + "'");
        }
    }

    void ExpectEq(const char* name, const std::wstring& actual, const std::wstring& expected)
    {
        if (actual != expected)
        {
            Fail(name, "wide command line mismatch");
        }
    }
}

int main()
{
    using registration::RegistrationScope;

    ExpectTrue("machine-wide flag selects Machine",
               registration::ResolveScope(true) == RegistrationScope::Machine);
    ExpectTrue("default flag selects CurrentUser",
               registration::ResolveScope(false) == RegistrationScope::CurrentUser);

    ExpectEq("current-user autostart args",
             registration::DefaultAutostartLaunchArgs(RegistrationScope::CurrentUser),
             "--autostart");
    ExpectEq("machine-wide autostart args skip task rewrite",
             registration::DefaultAutostartLaunchArgs(RegistrationScope::Machine),
             "--autostart --no-scheduled-task");

    ExpectTrue("per-user autostart recreates the task",
               registration::ShouldRecreateTaskOnAutostart(false, true, false));
    ExpectFalse("temporary copies skip task recreation",
                registration::ShouldRecreateTaskOnAutostart(true, true, false));
    ExpectFalse("non-autostart runs skip task recreation",
                registration::ShouldRecreateTaskOnAutostart(false, false, false));
    ExpectFalse("machine-wide logon skips task recreation",
                registration::ShouldRecreateTaskOnAutostart(false, true, true));

    ExpectEq("plain path is quoted",
             registration::BuildAutostartCommandLine(LR"(C:\Tools\Updater.exe)", "--autostart"),
             LR"("C:\Tools\Updater.exe" --autostart)");
    ExpectEq("spaces in the install path stay inside quotes",
             registration::BuildAutostartCommandLine(LR"(C:\Program Files\App\Updater.exe)",
                                                     "--autostart --no-scheduled-task"),
             LR"("C:\Program Files\App\Updater.exe" --autostart --no-scheduled-task)");
    ExpectEq("embedded quotes are escaped",
             registration::BuildAutostartCommandLine(LR"(C:\foo"bar\Updater.exe)", "--autostart"),
             LR"("C:\foo\"bar\Updater.exe" --autostart)");
    ExpectEq("trailing backslash is doubled before the closing quote",
             registration::BuildAutostartCommandLine(LR"(C:\foo\)", "--autostart"),
             LR"("C:\foo\\" --autostart)");
    ExpectEq("unicode install paths are preserved",
             registration::BuildAutostartCommandLine(LR"(C:\Program Files\Ünïcode\Updater.exe)", "--autostart"),
             LR"("C:\Program Files\Ünïcode\Updater.exe" --autostart)");
    ExpectEq("empty launch args leave only the quoted path",
             registration::BuildAutostartCommandLine(LR"(C:\Tools\Updater.exe)", ""),
             LR"("C:\Tools\Updater.exe")");

    ExpectTrue("BUILTIN\\Users SID is locale-independent",
               std::wstring(registration::kBuiltinUsersGroupSid) == L"S-1-5-32-545");

    if (g_failed != 0)
    {
        std::fprintf(stderr, "%d assertion(s) failed\n", g_failed);
        return 1;
    }

    std::puts("RegistrationScopeTests passed");
    return 0;
}
