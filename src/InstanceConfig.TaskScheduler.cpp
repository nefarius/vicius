#include "pch.h"
#include "Common.h"
#include "InstanceConfig.hpp"
#include "Raii.h"
#include "RegistrationScope.h"

#include <winrt/base.h>

namespace
{
    std::unexpected<std::string> TaskError(const char* operation, HRESULT hr)
    {
        return std::unexpected(std::format("{} failed (hr=0x{:08X})", operation, static_cast<unsigned>(hr)));
    }

    std::expected<winrt::com_ptr<ITaskService>, std::string> ConnectTaskService()
    {
        winrt::com_ptr<ITaskService> service;
        if (const auto hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_ITaskService, service.put_void()); FAILED(hr))
            return TaskError("Create Task Scheduler service", hr);
        if (const auto hr = service->Connect({}, {}, {}, {}); FAILED(hr))
            return TaskError("Connect to Task Scheduler", hr);
        return service;
    }
}

std::expected<void, std::string> models::InstanceConfig::CreateScheduledTask(
    const std::string& launchArgs, const registration::RegistrationScope scope) const
try
{
    const winapi::ScopedComInit apartment(COINIT_APARTMENTTHREADED);
    if (FAILED(apartment.result()) && apartment.result() != RPC_E_CHANGED_MODE)
        return TaskError("Initialize COM", apartment.result());

    const auto service = ConnectTaskService();
    if (!service)
        return std::unexpected(service.error());

    winrt::com_ptr<ITaskFolder> root;
    if (const auto hr = (*service)->GetFolder(_bstr_t(L"\\"), root.put()); FAILED(hr))
        return TaskError("Get root task folder", hr);

    winrt::com_ptr<ITaskDefinition> task;
    if (const auto hr = (*service)->NewTask(0, task.put()); FAILED(hr))
        return TaskError("Create task definition", hr);

    const _bstr_t name(ConvertAnsiToWide(appFilename).c_str());
    winrt::com_ptr<IRegistrationInfo> registration;
    if (const auto hr = task->get_RegistrationInfo(registration.put()); FAILED(hr))
        return TaskError("Get task registration info", hr);
    if (const auto hr = registration->put_Author(name); FAILED(hr))
        return TaskError("Set task author", hr);

    winrt::com_ptr<ITriggerCollection> triggers;
    if (const auto hr = task->get_Triggers(triggers.put()); FAILED(hr))
        return TaskError("Get task triggers", hr);
    winrt::com_ptr<ITrigger> trigger;
    if (const auto hr = triggers->Create(TASK_TRIGGER_DAILY, trigger.put()); FAILED(hr))
        return TaskError("Create daily trigger", hr);
    winrt::com_ptr<IDailyTrigger> daily;
    if (const auto hr = trigger->QueryInterface(__uuidof(IDailyTrigger), daily.put_void()); FAILED(hr))
        return TaskError("Get daily trigger interface", hr);
    if (const auto hr = daily->put_Id(_bstr_t(L"DailyTrigger")); FAILED(hr))
        return TaskError("Set daily trigger ID", hr);

    // Spread start times so installations do not all contact the server at once.
    thread_local std::mt19937_64 rng{std::random_device{}()};
    const auto hour = std::uniform_int_distribution<int>(6, 22)(rng);
    const auto minute = std::uniform_int_distribution<int>(1, 59)(rng);
    const auto boundary = std::format(L"2023-01-01T{:02}:{:02}:00", hour, minute);
    if (const auto hr = daily->put_StartBoundary(_bstr_t(boundary.c_str())); FAILED(hr))
        return TaskError("Set daily trigger start boundary", hr);
    if (const auto hr = daily->put_DaysInterval(1); FAILED(hr))
        return TaskError("Set daily trigger interval", hr);

    winrt::com_ptr<IActionCollection> actions;
    if (const auto hr = task->get_Actions(actions.put()); FAILED(hr))
        return TaskError("Get task actions", hr);
    winrt::com_ptr<IAction> action;
    if (const auto hr = actions->Create(TASK_ACTION_EXEC, action.put()); FAILED(hr))
        return TaskError("Create executable action", hr);
    winrt::com_ptr<IExecAction> exec;
    if (const auto hr = action->QueryInterface(__uuidof(IExecAction), exec.put_void()); FAILED(hr))
        return TaskError("Get executable action interface", hr);
    if (const auto hr = exec->put_Path(_bstr_t(appPath.c_str())); FAILED(hr))
        return TaskError("Set executable action path", hr);
    const auto args = std::format("{} {} {}", launchArgs, NV_CLI_PARAM_LOG_LEVEL,
                                  magic_enum::enum_name(spdlog::get_level()));
    if (const auto hr = exec->put_Arguments(_bstr_t(ConvertAnsiToWide(args).c_str())); FAILED(hr))
        return TaskError("Set executable action arguments", hr);

    winrt::com_ptr<IPrincipal> principal;
    if (const auto hr = task->get_Principal(principal.put()); FAILED(hr))
        return TaskError("Get task principal", hr);

    const bool machineWide = scope == registration::RegistrationScope::Machine;
    const TASK_LOGON_TYPE logonType = machineWide ? TASK_LOGON_GROUP : TASK_LOGON_INTERACTIVE_TOKEN;
    if (machineWide)
    {
        if (const auto hr = principal->put_Id(_bstr_t(L"Users")); FAILED(hr))
            return TaskError("Set task principal ID", hr);
        if (const auto hr = principal->put_GroupId(_bstr_t(registration::kBuiltinUsersGroupSid)); FAILED(hr))
            return TaskError("Set task principal group", hr);
    }
    else
    {
        if (const auto hr = principal->put_Id(_bstr_t(L"Author")); FAILED(hr))
            return TaskError("Set task principal ID", hr);
    }
    if (const auto hr = principal->put_LogonType(logonType); FAILED(hr))
        return TaskError("Set task logon type", hr);
    if (const auto hr = principal->put_RunLevel(TASK_RUNLEVEL_LUA); FAILED(hr))
        return TaskError("Set least-privilege task run level", hr);

    winrt::com_ptr<ITaskSettings> settings;
    if (const auto hr = task->get_Settings(settings.put()); FAILED(hr))
        return TaskError("Get task settings", hr);
    if (const auto hr = settings->put_StartWhenAvailable(VARIANT_TRUE); FAILED(hr))
        return TaskError("Set start when available", hr);
    if (machineWide)
    {
        if (const auto hr = settings->put_MultipleInstances(TASK_INSTANCES_PARALLEL); FAILED(hr))
            return TaskError("Set parallel task instances", hr);
    }

    winrt::com_ptr<IRegisteredTask> registered;
    if (const auto hr = root->RegisterTaskDefinition(name, task.get(), TASK_CREATE_OR_UPDATE,
            {}, {}, logonType, _variant_t(L""), registered.put()); FAILED(hr))
        return TaskError("Register task definition", hr);
    return {};
}
catch (const _com_error& error)
{
    return TaskError("Prepare Task Scheduler arguments", error.Error());
}

std::expected<void, std::string> models::InstanceConfig::RemoveScheduledTask(
    const registration::RegistrationScope scope) const
try
{
    const winapi::ScopedComInit apartment(COINIT_APARTMENTTHREADED);
    if (FAILED(apartment.result()) && apartment.result() != RPC_E_CHANGED_MODE)
        return TaskError("Initialize COM", apartment.result());

    const auto service = ConnectTaskService();
    if (!service)
        return std::unexpected(service.error());

    winrt::com_ptr<ITaskFolder> root;
    if (const auto hr = (*service)->GetFolder(_bstr_t(L"\\"), root.put()); FAILED(hr))
        return TaskError("Get root task folder", hr);

    const _bstr_t name(ConvertAnsiToWide(appFilename).c_str());
    if (scope == registration::RegistrationScope::CurrentUser)
    {
        winrt::com_ptr<IRegisteredTask> existing;
        const auto getHr = root->GetTask(name, existing.put());
        if (getHr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
            return {};
        if (FAILED(getHr))
            return TaskError("Get scheduled task", getHr);

        winrt::com_ptr<ITaskDefinition> definition;
        if (const auto hr = existing->get_Definition(definition.put()); FAILED(hr))
            return TaskError("Get scheduled task definition", hr);
        winrt::com_ptr<IPrincipal> principal;
        if (const auto hr = definition->get_Principal(principal.put()); FAILED(hr))
            return TaskError("Get scheduled task principal", hr);

        TASK_LOGON_TYPE logonType = TASK_LOGON_NONE;
        if (const auto hr = principal->get_LogonType(&logonType); FAILED(hr))
            return TaskError("Get scheduled task logon type", hr);
        _bstr_t groupId;
        if (const auto hr = principal->get_GroupId(groupId.GetAddress()); FAILED(hr))
            return TaskError("Get scheduled task group", hr);

        const bool machineWideTask = logonType == TASK_LOGON_GROUP ||
            (groupId.length() > 0 &&
             CompareStringOrdinal(groupId, -1, registration::kBuiltinUsersGroupSid, -1, TRUE) == CSTR_EQUAL);
        if (machineWideTask)
        {
            spdlog::info("Leaving machine-wide Scheduled Task '{}' in place during per-user uninstall",
                         appFilename);
            return {};
        }
    }

    if (const auto hr = root->DeleteTask(name, 0); FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
        return TaskError("Delete scheduled task", hr);
    return {};
}
catch (const _com_error& error)
{
    return TaskError("Prepare Task Scheduler arguments", error.Error());
}
