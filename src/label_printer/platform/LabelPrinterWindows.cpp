// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "label_printer/core/LabelPrinterPrivate.h"

#include "core/inventory/InventoryInternals.h"
#include "platform/system/WindowsText.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>

#ifdef _WIN32
#include <windows.h>
#include <winspool.h>

#pragma comment(lib, "Winspool.lib")
#endif

namespace inventatory {

using namespace std;
using namespace label_printer_detail;

namespace {

string windowsErrorText(unsigned long code) {
#ifdef _WIN32
  if (code == 0) {
    return "Unknown error";
  }

  LPWSTR buffer = nullptr;
  const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
  const DWORD length = FormatMessageW(flags, nullptr, static_cast<DWORD>(code), 0, reinterpret_cast<LPWSTR>(&buffer), 0,
                                      nullptr);
  if (length == 0 || buffer == nullptr) {
    return "Windows error " + to_string(code);
  }

  wstring wide(buffer, length);
  LocalFree(buffer);
  // One line, converted from UTF-16 so localized text is not reduced to '?'.
  for (wchar_t& ch : wide) {
    if (ch == L'\r' || ch == L'\n') {
      ch = L' ';
    }
  }
  const string result = trim(wideToUtf8(wide));
  return result.empty() ? "Windows error " + to_string(code) : result;
#else
  (void)code;
  return "Windows error";
#endif
}

#ifdef _WIN32
PrinterQueueInfo makePrinterInfo(const wstring& name, const wstring& driver, const wstring& port, DWORD status,
                                 bool isDefault) {
  PrinterQueueInfo info;
  info.name = wideToUtf8(name);
  info.driverName = wideToUtf8(driver);
  info.portName = wideToUtf8(port);
  info.isDefault = isDefault;

  vector<string> statusParts;
  if (status == 0) {
    info.isReady = true;
    statusParts.push_back("Ready");
  } else {
    if (status & PRINTER_STATUS_PAUSED) {
      statusParts.push_back("Paused");
    }
    if (status & PRINTER_STATUS_OFFLINE) {
      statusParts.push_back("Offline");
    }
    if (status & PRINTER_STATUS_ERROR) {
      statusParts.push_back("Error");
    }
    if (status & PRINTER_STATUS_PAPER_OUT) {
      statusParts.push_back("Label stock empty");
    }
    if (status & PRINTER_STATUS_NOT_AVAILABLE) {
      statusParts.push_back("Not available");
    }
    if (status & PRINTER_STATUS_NO_TONER) {
      statusParts.push_back("Media error");
    }
    if (status & PRINTER_STATUS_DOOR_OPEN) {
      statusParts.push_back("Door open");
    }
    // Working flags do not make a printer unready. Any other unnamed flag (a paper jam) needs
    // attention.
    const DWORD named = PRINTER_STATUS_PAUSED | PRINTER_STATUS_OFFLINE | PRINTER_STATUS_ERROR |
                        PRINTER_STATUS_PAPER_OUT | PRINTER_STATUS_NOT_AVAILABLE | PRINTER_STATUS_NO_TONER |
                        PRINTER_STATUS_DOOR_OPEN;
    const DWORD working = PRINTER_STATUS_PRINTING | PRINTER_STATUS_BUSY | PRINTER_STATUS_WARMING_UP |
                          PRINTER_STATUS_PROCESSING | PRINTER_STATUS_POWER_SAVE | PRINTER_STATUS_WAITING |
                          PRINTER_STATUS_INITIALIZING | PRINTER_STATUS_IO_ACTIVE;
    if (const DWORD unknown = status & ~(named | working)) {
      char hex[32];
      snprintf(hex, sizeof(hex), "Needs attention (0x%lX)", static_cast<unsigned long>(unknown));
      statusParts.push_back(hex);
    }
    info.isReady = statusParts.empty();
  }
  if (statusParts.empty()) {
    statusParts.push_back("Ready");
  }
  info.statusText = join(statusParts, ';');
  return info;
}

// Opens a printer that is installed here. The name may come from a restored backup, and Windows would sign
// in to any computer that a name like \\host\printer points to. Null with the error of Windows set.
HANDLE openInstalledPrinter(const wstring& name) {
  // Level 4 reads the names of this computer only and asks no print server.
  const DWORD flags = PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS;
  DWORD bytesNeeded = 0;
  DWORD count = 0;
  EnumPrintersW(flags, nullptr, 4, nullptr, 0, &bytesNeeded, &count);
  vector<BYTE> buffer(bytesNeeded);
  if (bytesNeeded == 0 || !EnumPrintersW(flags, nullptr, 4, buffer.data(), bytesNeeded, &bytesNeeded, &count))
    count = 0;
  const auto* entries = reinterpret_cast<const PRINTER_INFO_4W*>(buffer.data());
  const bool installed = any_of(entries, entries + count, [&](const PRINTER_INFO_4W& entry) {
    return entry.pPrinterName != nullptr &&
           CompareStringOrdinal(entry.pPrinterName, -1, name.c_str(), -1, TRUE) == CSTR_EQUAL;
  });
  if (!installed) {
    SetLastError(ERROR_INVALID_PRINTER_NAME);
    return nullptr;
  }
  PRINTER_DEFAULTSW defaults{};
  defaults.DesiredAccess = PRINTER_ACCESS_USE;
  HANDLE handle = nullptr;
  return OpenPrinterW(const_cast<LPWSTR>(name.c_str()), &handle, &defaults) ? handle : nullptr;
}

class WindowsPrinterBackend final : public PrinterBackend {
 public:
  vector<PrinterQueueInfo> enumeratePrinters() const override {
    vector<PrinterQueueInfo> printers;
    DWORD bytesNeeded = 0;
    DWORD count = 0;
    const DWORD flags = PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS;
    EnumPrintersW(flags, nullptr, 2, nullptr, 0, &bytesNeeded, &count);
    if (bytesNeeded == 0) {
      return printers;
    }

    vector<BYTE> buffer(bytesNeeded);
    if (!EnumPrintersW(flags, nullptr, 2, buffer.data(), bytesNeeded, &bytesNeeded, &count)) {
      return printers;
    }

    const auto* entries = reinterpret_cast<PRINTER_INFO_2W*>(buffer.data());
    printers.reserve(count);
    for (DWORD index = 0; index < count; ++index) {
      const auto& entry = entries[index];
      printers.push_back(makePrinterInfo(entry.pPrinterName ? entry.pPrinterName : L"",
                                         entry.pDriverName ? entry.pDriverName : L"",
                                         entry.pPortName ? entry.pPortName : L"", entry.Status,
                                         (entry.Attributes & PRINTER_ATTRIBUTE_DEFAULT) != 0));
    }

    sort(printers.begin(), printers.end(), [](const PrinterQueueInfo& lhs, const PrinterQueueInfo& rhs) {
      if (lhs.isDefault != rhs.isDefault) {
        return lhs.isDefault > rhs.isDefault;
      }
      return toLower(lhs.name) < toLower(rhs.name);
    });
    return printers;
  }

  PrinterCheckResult probePrinter(const string& printerName) const override {
    PrinterCheckResult result;
    if (trim(printerName).empty()) {
      result.message = "Choose your label printer first";
      return result;
    }

    const auto wideName = utf8ToWide(printerName);
    if (wideName.empty()) {
      result.message = "the name of the printer can't be used";
      return result;
    }

    HANDLE handle = openInstalledPrinter(wideName);
    if (handle == nullptr) {
      result.message = "the printer can't be opened: " + windowsErrorText(GetLastError());
      return result;
    }

    unique_ptr<void, decltype(&ClosePrinter)> printerHandle(handle, ClosePrinter);
    DWORD bytesNeeded = 0;
    if (!GetPrinterW(handle, 2, nullptr, 0, &bytesNeeded)) {
      // Expect ERROR_INSUFFICIENT_BUFFER here; any other error must not be reported as ready.
      const DWORD sizingError = GetLastError();
      if (sizingError != ERROR_INSUFFICIENT_BUFFER) {
        result.message = "the printer can't be asked: " + windowsErrorText(sizingError);
        return result;
      }
    }
    if (bytesNeeded == 0) {
      result.ok = true;
      result.message = "ready";
      return result;
    }

    vector<BYTE> buffer(bytesNeeded);
    if (!GetPrinterW(handle, 2, buffer.data(), bytesNeeded, &bytesNeeded)) {
      result.message = "the printer can't be asked: " + windowsErrorText(GetLastError());
      return result;
    }

    const auto* info = reinterpret_cast<PRINTER_INFO_2W*>(buffer.data());
    const auto queue = makePrinterInfo(info->pPrinterName ? info->pPrinterName : L"",
                                       info->pDriverName ? info->pDriverName : L"",
                                       info->pPortName ? info->pPortName : L"", info->Status,
                                       (info->Attributes & PRINTER_ATTRIBUTE_DEFAULT) != 0);
    result.ok = queue.isReady;
    result.message = queue.statusText;
    return result;
  }

  bool sendRawJob(const string& printerName, const string& jobName, const string& zpl, string* error) const override {
    const auto wideName = utf8ToWide(printerName);
    if (wideName.empty()) {
      if (error != nullptr) {
        *error = "the name of the printer can't be used";
      }
      return false;
    }

    HANDLE handle = openInstalledPrinter(wideName);
    if (handle == nullptr) {
      if (error != nullptr) {
        *error = "the printer can't be opened: " + windowsErrorText(GetLastError());
      }
      return false;
    }

    unique_ptr<void, decltype(&ClosePrinter)> printerHandle(handle, ClosePrinter);

    DOC_INFO_1W doc{};
    const auto jobWide = utf8ToWide(jobName);
    const auto rawWide = utf8ToWide("RAW");
    doc.pDocName = const_cast<LPWSTR>(jobWide.empty() ? L"Inventatory Label" : jobWide.c_str());
    doc.pOutputFile = nullptr;
    doc.pDatatype = const_cast<LPWSTR>(rawWide.empty() ? L"RAW" : rawWide.c_str());

    if (StartDocPrinterW(handle, 1, reinterpret_cast<LPBYTE>(&doc)) == 0) {
      if (error != nullptr) {
        *error = "printing didn't start: " + windowsErrorText(GetLastError());
      }
      return false;
    }

    bool success = false;
    const auto endDoc = [&]() { return EndDocPrinter(handle) != FALSE; };

    do {
      if (!StartPagePrinter(handle)) {
        if (error != nullptr) {
          *error = "printing didn't start: " + windowsErrorText(GetLastError());
        }
        break;
      }

      DWORD bytesWritten = 0;
      if (!WritePrinter(handle, const_cast<char*>(zpl.data()), static_cast<DWORD>(zpl.size()), &bytesWritten) ||
          bytesWritten != zpl.size()) {
        if (error != nullptr) {
          *error = "the printer stopped halfway: " + windowsErrorText(GetLastError());
        }
        break;
      }

      if (!EndPagePrinter(handle)) {
        if (error != nullptr) {
          *error = "the printer stopped halfway: " + windowsErrorText(GetLastError());
        }
        break;
      }

      success = true;
    } while (false);

    const bool documentClosed = endDoc();
    if (success && !documentClosed) {
      if (error != nullptr) {
        *error = "the printer stopped halfway: " + windowsErrorText(GetLastError());
      }
      success = false;
    }
    return success;
  }
};
#endif

}  // namespace

unique_ptr<PrinterBackend> createPlatformPrinterBackend() {
#ifdef _WIN32
  return make_unique<WindowsPrinterBackend>();
#else
  return nullptr;
#endif
}

}  // namespace inventatory
