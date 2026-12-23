#pragma once

#if defined(_WIN32)
// Bonjour's Windows API uses Winsock types and must precede windows.h.
#include <winsock2.h>
#endif
#include <QtGlobal>
#include <dns_sd.h>
#include <functional>
#include <memory>

// Function pointers and the corresponding library lease are plain data. An
// operation holds a copy until its DNSServiceRef is deallocated, including
// when the discovery service has already scheduled deferred deletion.
struct DnsSdFunctions final {
    std::shared_ptr<void> library;
    decltype(&DNSServiceRegister) registerService = nullptr;
    decltype(&DNSServiceBrowse) browse = nullptr;
    decltype(&DNSServiceResolve) resolve = nullptr;
    decltype(&DNSServiceRefSockFD) socket = nullptr;
    decltype(&DNSServiceProcessResult) process = nullptr;
    decltype(&DNSServiceRefDeallocate) deallocate = nullptr;
    decltype(&TXTRecordCreate) txtCreate = nullptr;
    decltype(&TXTRecordSetValue) txtSetValue = nullptr;
    decltype(&TXTRecordGetLength) txtLength = nullptr;
    decltype(&TXTRecordGetBytesPtr) txtBytes = nullptr;
    decltype(&TXTRecordGetValuePtr) txtValue = nullptr;
    decltype(&TXTRecordDeallocate) txtDeallocate = nullptr;
#if defined(Q_OS_DARWIN) || defined(Q_OS_WIN)
    decltype(&DNSServiceGetAddrInfo) addressInfo = nullptr;
#endif
};

// Resolving a partial table is allowed; callers must check the complete table
// before starting an operation. The supplied lease owns the library lifetime.
using DnsSdResolver = std::function<QFunctionPointer(const char *)>;
[[nodiscard]] DnsSdFunctions resolveDnsSdFunctions(const DnsSdResolver &resolve,
                                                   std::shared_ptr<void> lease = {});
[[nodiscard]] bool dnsSdFunctionsAvailable(const DnsSdFunctions &functions) noexcept;

// Windows searches only the executable directory, explicitly added DLL
// directories and System32. Other platforms retain their linked system API.
[[nodiscard]] DnsSdFunctions loadDnsSdFunctions();
