#include "pch.h"
#include "Util.h"
#include "InstanceConfig.hpp"
#pragma warning(disable: 4244)
#include <inja/inja.hpp>
#pragma warning(default: 4244)
#include "inipp.h"

namespace
{
    bool IsLocalTemplatePath(std::string_view path)
    {
        const auto isSeparator = [](char ch) { return ch == '\\' || ch == '/'; };
        if (path.find('\0') != std::string_view::npos)
        {
            return false;
        }
        if (path.size() < 2 || !isSeparator(path[0]) || !isSeparator(path[1]))
        {
            return true;
        }

        // Reject UNC and device paths, but keep extended-length drive paths.
        return path.starts_with(R"(\\?\)") && path.size() >= 7 &&
               ((path[4] >= 'a' && path[4] <= 'z') || (path[4] >= 'A' && path[4] <= 'Z')) &&
               path[5] == ':' && path[6] == '\\';
    }

    std::optional<std::wstring> ReadEnvironmentVariable(const std::wstring& name)
    {
        SetLastError(ERROR_SUCCESS);
        DWORD size = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
        if (size == 0)
        {
            return GetLastError() == ERROR_SUCCESS ? std::optional{std::wstring{}} : std::nullopt;
        }

        std::wstring value(size, L'\0');
        for (;;)
        {
            SetLastError(ERROR_SUCCESS);
            const DWORD written = GetEnvironmentVariableW(name.c_str(), value.data(), size);
            if (written == 0 && GetLastError() != ERROR_SUCCESS)
            {
                return std::nullopt;
            }
            if (written < size)
            {
                value.resize(written);
                return value;
            }
            size = written;
            value.resize(size);
        }
    }

    std::optional<std::wstring> ExpandEnvironmentString(const std::wstring& input)
    {
        std::wstring value;
        DWORD size = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
        while (size != 0)
        {
            value.resize(size);
            const DWORD written = ExpandEnvironmentStringsW(input.c_str(), value.data(), size);
            if (written != 0 && written <= size)
            {
                value.resize(written - 1); // The count includes the terminator.
                return value;
            }
            size = written;
        }
        return std::nullopt;
    }
}

std::expected<std::string, std::string>
models::InstanceConfig::RenderInjaTemplate(const std::string& tpl, const json& data) const
try
{
    inja::Environment env;
    env.set_search_included_templates_in_files(false);

    // provides reading environment variable, example: envar("PROGRAMDATA") -> C:\ProgramData
    env.add_callback(
      "envar",
      [](const inja::Arguments& args)
      {
          if (args.empty())
          {
              return std::string{};
          }

          const auto envarName = args.at(0)->get<std::string>();

          if (const auto value = ReadEnvironmentVariable(ConvertAnsiToWide(envarName)))
          {
              return ConvertWideToANSI(*value);
          }

          return args.size() > 1 ? args.at(1)->get<std::string>() : std::string{};
      });

    // reads a registry value, mandatory params:
    // - view
    // - hive
    // - key
    // - value
    //
    // optional param:
    // - default/fallback value if not found
    env.add_callback("regval",
                     [](const inja::Arguments& args)
                     {
                         std::string defaultRet{};

                         if (args.size() < 4)
                         {
                             return defaultRet;
                         }

                         if (args.size() > 4)
                         {
                             defaultRet = args.at(4)->get<std::string>();
                         }

                         const auto viewName = args.at(0)->get<std::string>();
                         const auto view = magic_enum::enum_cast<RegistryView>(viewName);
                         const auto hiveName = args.at(1)->get<std::string>();
                         const auto subKeyValue = args.at(2)->get<std::string>();
                         const auto subKey = ConvertAnsiToWide(subKeyValue);
                         const auto valueNameValue = args.at(3)->get<std::string>();
                         const auto valueName = ConvertAnsiToWide(valueNameValue);

                         HKEY hive = nullptr;

                         const auto regHive = magic_enum::enum_cast<RegistryHive>(hiveName);

                         if (!regHive.has_value())
                         {
                             spdlog::error("Unsupported hive provided");
                             return defaultRet;
                         }

                         switch (regHive.value())
                         {
                             case RegistryHive::HKCU:
                                 hive = HKEY_CURRENT_USER;
                                 break;
                             case RegistryHive::HKLM:
                                 hive = HKEY_LOCAL_MACHINE;
                                 break;
                             case RegistryHive::HKCR:
                                 hive = HKEY_CLASSES_ROOT;
                                 break;
                             case RegistryHive::Invalid:
                                 spdlog::error("Unsupported hive provided");
                                 return defaultRet;
                         }

                         winreg::RegKey key;
                         REGSAM flags = KEY_READ;

                         if (view.has_value() && view > RegistryView::Default)
                         {
                             flags |= static_cast<REGSAM>(view.value());
                         }

                         if (const winreg::RegResult result = key.TryOpen(hive, subKey, flags); !result)
                         {
                             spdlog::error("Failed to open {}\\{} key", hiveName, subKeyValue);
                             return defaultRet;
                         }

                         const auto& type = key.TryQueryValueType(valueName);

                         if (!type.IsValid())
                         {
                             spdlog::error("Couldn't get type of vale {}", valueNameValue);
                             return defaultRet;
                         }

                         std::stringstream valStream;

                         switch (type.GetValue())
                         {
                             case REG_BINARY:
                             {
                                 const auto ret = key.TryGetBinaryValue(valueName);

                                 if (!ret.IsValid())
                                 {
                                     spdlog::error("Failed to access value {}", valueNameValue);
                                     return defaultRet;
                                 }

                                 // convert to hex stream string
                                 json j = json::array();
                                 for (int i = 0; i < ret.GetValue().size(); ++i)
                                 {
                                     j.emplace_back(ret.GetValue().data()[ i ]);
                                 }

                                 valStream << j;

                                 break;
                             }
                             case REG_DWORD:
                             {
                                 const auto ret = key.TryGetDwordValue(valueName);

                                 if (!ret.IsValid())
                                 {
                                     spdlog::error("Failed to access value {}", valueNameValue);
                                     return defaultRet;
                                 }

                                 valStream << ret.GetValue();

                                 break;
                             }
                             case REG_EXPAND_SZ:
                             {
                                 const auto ret = key.TryGetExpandStringValue(valueName);
                                 if (!ret.IsValid())
                                 {
                                     spdlog::error("Failed to access value {}", valueNameValue);
                                     return defaultRet;
                                 }

                                 if (const auto expanded = ExpandEnvironmentString(ret.GetValue()))
                                 {
                                     valStream << ConvertWideToANSI(*expanded);
                                 }
                                 else
                                 {
                                     spdlog::warn("Failed to expand registry value {}", valueNameValue);
                                     valStream << ConvertWideToANSI(ret.GetValue());
                                 }

                                 break;
                             }
                             case REG_MULTI_SZ:
                             {
                                 const auto ret = key.TryGetMultiStringValue(valueName);

                                 if (!ret.IsValid())
                                 {
                                     spdlog::error("Failed to access value {}", valueNameValue);
                                     return defaultRet;
                                 }

                                 json j = json::array();
                                 for (int i = 0; i < ret.GetValue().size(); ++i)
                                 {
                                     j.emplace_back(ConvertWideToANSI(ret.GetValue()[ i ]));
                                 }

                                 valStream << j;

                                 break;
                             }
                             case REG_QWORD:
                             {
                                 const auto ret = key.TryGetQwordValue(valueName);

                                 if (!ret.IsValid())
                                 {
                                     spdlog::error("Failed to access value {}", valueNameValue);
                                     return defaultRet;
                                 }

                                 valStream << ret.GetValue();

                                 break;
                             }
                             case REG_SZ:
                             {
                                 const auto ret = key.TryGetStringValue(valueName);

                                 if (!ret.IsValid())
                                 {
                                     spdlog::error("Failed to access value {}", valueNameValue);
                                     return defaultRet;
                                 }

                                 valStream << ConvertWideToANSI(ret.GetValue());

                                 break;
                             }
                             default:
                                 spdlog::error("Unsupported value type {} detected", type.GetValue());
                                 return defaultRet;
                         }

                         std::string value = valStream.str();

                         spdlog::debug("value = {}", value);

                         return value;
                     });

    // reads a key value from a section of an INI file
    env.add_callback("inival",
                     [](const inja::Arguments& args)
                     {
                         std::string defaultRet{};

                         if (args.size() < 3)
                         {
                             return defaultRet;
                         }

                         if (args.size() > 3)
                         {
                             defaultRet = args.at(3)->get<std::string>();
                         }

                         const auto filePath = args.at(0)->get<std::string>();
                         if (!IsLocalTemplatePath(filePath))
                         {
                             spdlog::warn("Rejected non-local INI template path");
                             return defaultRet;
                         }
                         const auto section = args.at(1)->get<std::string>();
                         const auto keyName = args.at(2)->get<std::string>();

                         try
                         {
                             if (std::filesystem::file_size(filePath) <= 3)
                             {
                                 spdlog::warn("File {} is too small for successful parsing", filePath);
                                 return defaultRet;
                             }

                             inipp::Ini<char> ini;
                             std::ifstream is(filePath);

                             char a, b, c;
                             a = is.get();
                             b = is.get();
                             c = is.get();
                             // checks for UTF-8 BOM presence and skips it (1st found section extraction will fail otherwise)
                             if (a != static_cast<char>(0xEF) || b != static_cast<char>(0xBB) || c != static_cast<char>(0xBF))
                             {
                                 is.seekg(0);
                             }

                             ini.parse(is);

                             std::string value;
                             if (!inipp::get_value(ini.sections[ section ], keyName, value))
                             {
                                 spdlog::warn("Section {} not found", section);
                                 return defaultRet;
                             }

                             return value;
                         }
                         catch (const std::exception& e)
                         {
                             spdlog::error("Failed to read INI file {}, error {}", filePath, e.what());
                             return defaultRet;
                         }
                     });

    // simple logging function for debugging
    env.add_void_callback("log", 1,
                          [](const inja::Arguments& args)
                          {
                              const auto logMessage = args.at(0)->get<std::string>();

                              spdlog::debug("inja log message: {}", logMessage);
                          });

    // searches for installed products by regular expression
    env.add_callback(
      "productBy", 2,
      [](const inja::Arguments& args)
      {
          auto targetValue = args.at(0)->get<std::string>();
          const auto expression = args.at(1)->get<std::string>();

          json j = json::object();
          j[ "count" ] = std::to_string(0);
          json results = json::array();
          const auto regexFailure = [&j](const std::regex_error& error)
          {
              spdlog::error("productBy regex failed: {}", error.what());
              j[ "error" ] = error.what();
              return j;
          };
          std::regex productRegex;
          try
          {
              productRegex.assign(expression, std::regex_constants::icase);
          }
          catch (const std::regex_error& error)
          {
              return regexFailure(error);
          }

          const auto targetValueName = ConvertAnsiToWide(targetValue);
          util::toCamelCase(targetValue);

          winreg::RegKey key;
          REGSAM flags = KEY_READ;

          const auto baseKey = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall)";

          if (const winreg::RegResult result = key.TryOpen(HKEY_LOCAL_MACHINE, baseKey, flags); !result)
          {
              spdlog::error("Failed to open uninstall key");
              j[ "error" ] = "Failed to open uninstall key";
              return j;
          }

          const auto enumRet = key.TryEnumSubKeys();

          if (!enumRet.IsValid())
          {
              spdlog::error("Failed to enumerate sub-keys");
              j[ "error" ] = "Failed to enumerate sub-keys";
              return j;
          }

          // enumerate each sub-key (each represents an installed product)
          for (const auto& subKeyName : enumRet.GetValue())
          {
              // build full new path
              const auto subKeyPath = std::format(LR"({}\{})", baseKey, subKeyName);

              winreg::RegKey subKey;
              const winreg::RegResult subResult = subKey.TryOpen(HKEY_LOCAL_MACHINE, subKeyPath, flags);

              if (subResult.Failed())
              {
                  continue;
              }

              // attempts to extract the value by name provided by the caller
              const auto& value = subKey.TryGetStringValue(targetValueName);

              if (!value.IsValid())
              {
                  continue;
              }

              // regex match to queried value
              const auto displayName = ConvertWideToANSI(value.GetValue());
              try
              {
                  if (!std::regex_search(displayName, productRegex))
                  {
                      continue;
                  }
              }
              catch (const std::regex_error& error)
              {
                  return regexFailure(error);
              }

              json entry = json::object();

              //
              // Query for well-known properties
              //

              if (const auto& ret = subKey.TryGetStringValue(L"DisplayName"); ret)
              {
                  entry[ "displayName" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetStringValue(L"InstallLocation"); ret)
              {
                  entry[ "installLocation" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetStringValue(L"DisplayVersion"); ret)
              {
                  entry[ "displayVersion" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetStringValue(L"Publisher"); ret)
              {
                  entry[ "publisher" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetStringValue(L"InstallSource"); ret)
              {
                  entry[ "installSource" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetStringValue(L"InstallDate"); ret)
              {
                  entry[ "installDate" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetStringValue(L"UninstallString"); ret)
              {
                  entry[ "uninstallString" ] = ConvertWideToANSI(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetDwordValue(L"Language"); ret)
              {
                  entry[ "language" ] = std::to_string(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetDwordValue(L"MajorVersion"); ret)
              {
                  entry[ "majorVersion" ] = std::to_string(ret.GetValue());
              }

              if (const auto& ret = subKey.TryGetDwordValue(L"MinorVersion"); ret)
              {
                  entry[ "minorVersion" ] = std::to_string(ret.GetValue());
              }

              // avoid duplicates
              if (!entry.contains(targetValue))
              {
                  entry[ targetValue ] = displayName;
              }

              results.push_back(entry);
          }

          j[ "count" ] = std::to_string(results.size());
          j[ "results" ] = results;

          std::string value = j.dump(4, ' ', false, json::error_handler_t::replace);

          spdlog::debug("value = {}", value);

          return j;
      });

    // checks if two semantic version values are equal
    env.add_callback("versionEq", 2,
                     [](const inja::Arguments& args)
                     {
                         try
                         {
                             auto lhsValue = args.at(0)->get<std::string>();
                             auto rhsValue = args.at(1)->get<std::string>();

                             util::toSemVerCompatible(lhsValue);
                             util::toSemVerCompatible(rhsValue);

                             spdlog::debug("lhs = {}", lhsValue);
                             spdlog::debug("rhs = {}", rhsValue);

                             const semver::version lhs = semver::version::parse(lhsValue);
                             const semver::version rhs = semver::version::parse(rhsValue);

                             return util::CompareVersions(lhs, rhs) == 0;
                         }
                         catch (const std::exception& ex)
                         {
                             spdlog::error("Version conversion failed, error {}", ex.what());
                         }

                         return false;
                     });

    // checks if the first semantic version value is greater than the second
    env.add_callback("versionGt", 2,
                     [](const inja::Arguments& args)
                     {
                         try
                         {
                             auto lhsValue = args.at(0)->get<std::string>();
                             auto rhsValue = args.at(1)->get<std::string>();

                             util::toSemVerCompatible(lhsValue);
                             util::toSemVerCompatible(rhsValue);

                             spdlog::debug("lhs = {}", lhsValue);
                             spdlog::debug("rhs = {}", rhsValue);

                             const semver::version lhs = semver::version::parse(lhsValue);
                             const semver::version rhs = semver::version::parse(rhsValue);

                             return util::CompareVersions(lhs, rhs) > 0;
                         }
                         catch (const std::exception& ex)
                         {
                             spdlog::error("Version conversion failed, error {}", ex.what());
                         }

                         return false;
                     });

    // checks if the first semantic version value is lower than the second
    env.add_callback("versionLt", 2,
                     [](const inja::Arguments& args)
                     {
                         try
                         {
                             auto lhsValue = args.at(0)->get<std::string>();
                             auto rhsValue = args.at(1)->get<std::string>();

                             util::toSemVerCompatible(lhsValue);
                             util::toSemVerCompatible(rhsValue);

                             spdlog::debug("lhs = {}", lhsValue);
                             spdlog::debug("rhs = {}", rhsValue);

                             const semver::version lhs = semver::version::parse(lhsValue);
                             const semver::version rhs = semver::version::parse(rhsValue);

                             return util::CompareVersions(lhs, rhs) < 0;
                         }
                         catch (const std::exception& ex)
                         {
                             spdlog::error("Version conversion failed, error {}", ex.what());
                         }

                         return false;
                     });

    // checks if a file exists
    env.add_callback("exists", 1,
                     [](const inja::Arguments& args)
                     {
                         try
                         {
                             const auto filePathValue = args.at(0)->get<std::string>();
                             if (!IsLocalTemplatePath(filePathValue))
                             {
                                 spdlog::warn("Rejected non-local existence-check template path");
                                 return false;
                             }
                             spdlog::debug("filePathValue = {}", filePathValue);
                             const std::filesystem::path filePath{filePathValue};

                             return exists(filePath);
                         }
                         catch (const std::exception& ex)
                         {
                             spdlog::error("File existence check failed, error {}", ex.what());
                         }

                         return false;
                     });

    auto rendered = env.render(tpl, data);
    spdlog::debug("rendered = {}", rendered);

    return rendered;
}
catch (const std::exception& ex)
{
    return std::unexpected(std::format("Failed to render Inja template: {}", ex.what()));
}
