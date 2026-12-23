#include "DnsSdFunctions.h"
#include <utility>

#if defined(Q_OS_WIN)
#include <windows.h>
#endif

DnsSdFunctions resolveDnsSdFunctions(const DnsSdResolver &resolve, std::shared_ptr<void> lease) {
    DnsSdFunctions functions;
    functions.library = std::move(lease);
    if (!resolve) return functions;
#define IISOCIETYHELPER_RESOLVE(field, symbol) functions.field = reinterpret_cast<decltype(functions.field)>(resolve(#symbol))
    IISOCIETYHELPER_RESOLVE(registerService, DNSServiceRegister);
    IISOCIETYHELPER_RESOLVE(browse, DNSServiceBrowse);
    IISOCIETYHELPER_RESOLVE(resolve, DNSServiceResolve);
    IISOCIETYHELPER_RESOLVE(socket, DNSServiceRefSockFD);
    IISOCIETYHELPER_RESOLVE(process, DNSServiceProcessResult);
    IISOCIETYHELPER_RESOLVE(deallocate, DNSServiceRefDeallocate);
    IISOCIETYHELPER_RESOLVE(txtCreate, TXTRecordCreate);
    IISOCIETYHELPER_RESOLVE(txtSetValue, TXTRecordSetValue);
    IISOCIETYHELPER_RESOLVE(txtLength, TXTRecordGetLength);
    IISOCIETYHELPER_RESOLVE(txtBytes, TXTRecordGetBytesPtr);
    IISOCIETYHELPER_RESOLVE(txtValue, TXTRecordGetValuePtr);
    IISOCIETYHELPER_RESOLVE(txtDeallocate, TXTRecordDeallocate);
#if defined(Q_OS_DARWIN) || defined(Q_OS_WIN)
    IISOCIETYHELPER_RESOLVE(addressInfo, DNSServiceGetAddrInfo);
#endif
#undef IISOCIETYHELPER_RESOLVE
    return functions;
}

bool dnsSdFunctionsAvailable(const DnsSdFunctions &functions) noexcept {
    return functions.registerService && functions.browse && functions.resolve && functions.socket
        && functions.process && functions.deallocate && functions.txtCreate && functions.txtSetValue
        && functions.txtLength && functions.txtBytes && functions.txtValue && functions.txtDeallocate
#if defined(Q_OS_DARWIN) || defined(Q_OS_WIN)
        && functions.addressInfo
#endif
        ;
}

DnsSdFunctions loadDnsSdFunctions() {
#if defined(Q_OS_WIN)
    // No current-directory or arbitrary PATH search. The module is optional;
    // its lease survives until every associated DNSServiceRef is released.
    auto *module = LoadLibraryExW(L"dnssd.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS);
    if (!module) return {};
    std::shared_ptr<void> lease(module, [](void *handle) { FreeLibrary(static_cast<HMODULE>(handle)); });
    return resolveDnsSdFunctions([module](const char *name) {
        return reinterpret_cast<QFunctionPointer>(GetProcAddress(module, name));
    }, std::move(lease));
#else
    DnsSdFunctions functions;
    functions.registerService = &DNSServiceRegister;
    functions.browse = &DNSServiceBrowse;
    functions.resolve = &DNSServiceResolve;
    functions.socket = &DNSServiceRefSockFD;
    functions.process = &DNSServiceProcessResult;
    functions.deallocate = &DNSServiceRefDeallocate;
    functions.txtCreate = &TXTRecordCreate;
    functions.txtSetValue = &TXTRecordSetValue;
    functions.txtLength = &TXTRecordGetLength;
    functions.txtBytes = &TXTRecordGetBytesPtr;
    functions.txtValue = &TXTRecordGetValuePtr;
    functions.txtDeallocate = &TXTRecordDeallocate;
#if defined(Q_OS_DARWIN)
    functions.addressInfo = &DNSServiceGetAddrInfo;
#endif
    return functions;
#endif
}
