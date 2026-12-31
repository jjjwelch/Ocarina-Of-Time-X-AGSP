// testname.cpp -- which resource of the archives lies at an address (testgame.c SB_PICK)
#include "ship/Context.h"
#include "ship/resource/ResourceManager.h"
#include <string>
extern "C" const char* T_named(const void* at) {
    static std::string found;
    found = "?";
    Ship::Context::GetRawInstance()->GetResourceManager()->ForEachCached([&](std::string_view path, Ship::IResource* res) {
        const char* p = (const char*)res->GetRawPointer();
        if (p != nullptr && (const char*)at >= p && (const char*)at < p + res->GetPointerSize()) found = std::string(path);
    });
    return found.c_str();
}
