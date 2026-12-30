#pragma once

#include "WindowsCommandLine.h"

#include <string>
#include <string_view>

// Dependency-free registration policy. The unit-test project compiles this header
// directly, so it must not include Windows headers or anything from vcpkg.

namespace registration
{
    enum class RegistrationScope
    {
        CurrentUser,
        Machine,
    };

    /** Locale-independent SID for BUILTIN\Users. */
    inline constexpr const wchar_t* kBuiltinUsersGroupSid = L"S-1-5-32-545";

    [[nodiscard]] inline RegistrationScope ResolveScope(const bool machineWide)
    {
        return machineWide ? RegistrationScope::Machine : RegistrationScope::CurrentUser;
    }

    /**
     * \brief Default Run-key arguments for the given registration scope.
     *
     * Machine-wide logon must skip Scheduled Task recreation: the machine task is
     * owned by an elevated installer, and a standard user cannot rewrite it.
     */
    [[nodiscard]] inline std::string_view DefaultAutostartLaunchArgs(const RegistrationScope scope)
    {
        return scope == RegistrationScope::Machine ? "--autostart --no-scheduled-task" : "--autostart";
    }

    [[nodiscard]] inline bool ShouldRecreateTaskOnAutostart(
        const bool isTemporary, const bool isAutostart, const bool noScheduledTask)
    {
        return !isTemporary && isAutostart && !noScheduledTask;
    }

    /**
     * \brief Builds a Run-key command line from a wide executable path and ASCII launch args.
     *
     * The executable path is quoted with CommandLineToArgvW rules so spaces and
     * Unicode install locations survive a later CreateProcess parse.
     */
    [[nodiscard]] inline std::wstring BuildAutostartCommandLine(
        const std::wstring_view exePath, const std::string_view launchArgs)
    {
        std::wstring command = winapi::QuoteWindowsArgument(exePath);
        if (!launchArgs.empty())
        {
            command += L' ';
            command.append(launchArgs.begin(), launchArgs.end());
        }
        return command;
    }
}
