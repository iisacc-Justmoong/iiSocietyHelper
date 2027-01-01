#pragma once
#include <filesystem>
#include <string>
#include <string_view>
namespace iiSocietyHelper::Sync::detail {
// NTFS ReplaceFile may expose the displaced provider preview as
// .<asset>.iisacc-preview~RF<hex>.TMP. Match the provider name and the
// short-lived suffix, never user annotations or general temporary files.
inline bool transientPreviewName(std::string_view name) {
    if (name.empty() || name.front()!='.') return false;
    const auto lower=[](char c){return c>='A' && c<='Z' ? char(c-'A'+'a') : c;};
    const auto ends=[&](std::string_view suffix) {
        if(name.size()<suffix.size())return false;
        const auto tail=name.substr(name.size()-suffix.size());
        for(std::size_t i=0;i<suffix.size();++i)if(lower(tail[i])!=suffix[i])return false;
        return true;
    };
    if(!ends(".tmp"))return false;
    name.remove_suffix(4);
    const auto marker=name.rfind('~');
    if(marker==name.npos || name.size()-marker<9 || name.size()-marker>11)return false;
    for(const char c:name.substr(marker+3))
        if(!((c>='0' && c<='9') || (lower(c)>='a' && lower(c)<='f')))return false;
    name=name.substr(0,marker+3);
    return ends(".iisacc-preview~rf");
}
inline bool transientPreviewPath(const std::filesystem::path &path) {
    const auto name=path.filename().u8string();
    return transientPreviewName(std::string(name.begin(),name.end()));
}
// Shared by native watch discovery and the replica index. Portable user-edited
// .iisacc.json annotations remain eligible; derived/state files never do.
inline bool providerIndexControlName(const std::filesystem::path &path) {
    const auto utf8 = path.filename().u8string(); std::string name(utf8.begin(), utf8.end());
    for (auto &c : name) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return name.starts_with(".society-") || name.starts_with(".iiwebserver-")
        || name == ".iisacc-temporary.lock" || name.ends_with(".iisacc-preview")
        || name.starts_with(".iifile-stage-") || name == ".iisacc-file-provider"
        || name.ends_with(".iisacc-lock");
}
}
