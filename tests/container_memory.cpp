#include <iiSocietyHelper/ContainerMemory.h>
#include <iostream>
#include <stdexcept>

/// The SDK owns immutable metadata even after a request and its provider die.
/// Exercise out-of-order delivery and replacement without real storage.
int main() {
    using Memory = iiSocietyHelper::native::ContainerMemory<std::string>;
    Memory memory;
    const auto first = memory.begin();
    const auto later = memory.begin();
    auto old = memory.publish(later, "one", "/drive", "files", {"/drive/Files", {{"a", {"item"}}}});
    if (!old || old->sections.at("files")->directories.at("a").front() != "item") return 1;
    if (memory.publish(first, "one", "/drive", "files", {"/drive/Files", {}})) return 2;
    auto model = memory.publish(memory.begin(), "one", "/drive", "models", {"/drive/Models", {}});
    if (!model || model->sections.at("files") != old->sections.at("files")) return 3;
    auto replacement = memory.publish(memory.begin(), "two", "/drive", "models", {"/drive/Models", {}});
    if (!replacement || replacement->sections.contains("files") || old->containerId != "one") return 4;
    const auto pending = memory.begin();
    memory.clear();
    if (memory.snapshot() || memory.publish(pending, "two", "/drive", "models", {})) return 5;
    return 0;
}
