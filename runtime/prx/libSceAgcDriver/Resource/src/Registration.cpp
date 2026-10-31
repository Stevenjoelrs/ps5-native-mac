// libSceAgcDriver resource registration and workload streams. Base: AnyPS5 libSceAgcDriver/Resource/src/
// Registration.cpp (GPL-2.0, @5507642), where every registration call answered RESOURCE_REGISTRATION_UNAVAILABLE.
// Port (our reconstruction): a real in-process registry, because the title does register resources: eboot
// 0x49bb590 registers an owner (sceAgcDriverRegisterOwner) and then 52 of its built-in shaders
// (sceAgcDriverRegisterResource, arguments rdi=&handle, esi=owner, rdx=memory, ecx=size, r8=name, r9d=type,
// [rsp]=user data, return values ignored). Registration only names memory for GPU tools, so the registry has no
// effect on rendering; it answers the queries consistently with what was registered.
//  * Handles: owners and resources share one counter, starting at 1 (0 is never a valid handle).
//  * Names: copied (the caller's string need not outlive the call); a null name is stored as ""; a name longer
//    than sceAgcDriverGetResourceRegistrationMaxNameLength (0xFC, AnyPS5) -> 0x8A6C0009.
//  * Errors (AgcDriverErrors.hpp): null output pointers, unknown handles, a resource for an unknown owner ->
//    0x8A6C0009 (InvalidArgument).
//  * sceAgcDriverGetResourceShaderGuid and sceAgcDriverFindResourcesPublic answer 0x8A6C9018
//    (RESOURCE_REGISTRATION_UNAVAILABLE, AnyPS5's code): a shader GUID comes from a shader binary's debug data,
//    which registration does not carry, and FindResourcesPublic's callback signature is not known; the title
//    never calls either (their SDK wrappers 0x49c5820 / 0x49c57c0 have no callers in the eboot). tracked as an open item.
//  * Workload streams (ids 1..31, AnyPS5): RegisterWorkloadStream marks the id registered; the libSceAgc workload
//    packet builders consult AgcDriverWorkloadStreamRegistered_nid_postfix. Port change (AnyPS5 returned 0 without
//    registering anything): the codes of KytyPS5's AgcDriverRegisterWorkloadStream - an id outside 1..31 or an id
//    already registered -> 0x8A6C0033, a null stream descriptor -> 0x8A6C0035 (AgcDriverErrors.hpp). Unregister
//    (not in Kyty) rejects an id outside 1..31 with 0x8A6C0033 and accepts an unregistered id (no-op).
#include "prx/libSceAgcDriver/Resource/include/Registration.hpp"
#include "prx/libSceAgcDriver/include/AgcDriverErrors.hpp"

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

namespace {

constexpr uint32_t RESOURCE_REGISTRATION_MAX_NAME_LENGTH = 0xfc;
constexpr uint32_t WORKLOAD_STREAM_MIN_ID = 1;
constexpr uint32_t WORKLOAD_STREAM_MAX_ID = 31;
constexpr int InvalidArgument = AgcDriver::Errors::InvalidArgument;

struct Owner {
    std::string name;
};

struct Resource {
    uint32_t owner;
    const void* memory;  // GDS resources: the GDS offset, as an address-sized value
    size_t size;
    std::string name;
    uint32_t type;
    uint64_t userData;
};

struct Registry {
    std::mutex mutex;
    uint32_t nextHandle = 1;
    std::map<uint32_t, Owner> owners;
    std::map<uint32_t, Resource> resources;
    std::optional<uint32_t> defaultOwner;
};

Registry& State() {
    static Registry registry;
    return registry;
}

bool CopyName(const char* name, std::string& out) {
    if (name == nullptr) {
        out.clear();
        return true;
    }
    const size_t length = strnlen(name, RESOURCE_REGISTRATION_MAX_NAME_LENGTH + 1);
    if (length > RESOURCE_REGISTRATION_MAX_NAME_LENGTH) return false;
    out.assign(name, length);
    return true;
}

int AddOwner(Registry& registry, std::string name, uint32_t* handle) {
    const uint32_t id = registry.nextHandle++;
    registry.owners.emplace(id, Owner{std::move(name)});
    *handle = id;
    return 0;
}

int AddResource(uint32_t* handle, uint32_t owner, const void* memory, size_t size, const char* name, uint32_t type, uint64_t userData) {
    if (handle == nullptr) return InvalidArgument;
    std::string copied;
    if (!CopyName(name, copied)) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    if (registry.owners.find(owner) == registry.owners.end()) return InvalidArgument;
    const uint32_t id = registry.nextHandle++;
    registry.resources.emplace(id, Resource{owner, memory, size, std::move(copied), type, userData});
    *handle = id;
    return 0;
}

uint32_t g_workloadStreams = 0;
std::mutex g_workloadStreamLock;

}  // namespace

extern "C" {

bool AgcDriverWorkloadStreamRegistered_nid_postfix(uint32_t streamId) {
    if (streamId < WORKLOAD_STREAM_MIN_ID || streamId > WORKLOAD_STREAM_MAX_ID) return false;
    std::lock_guard lock(g_workloadStreamLock);
    return (g_workloadStreams & (1u << streamId)) != 0;
}

int APS5_VABI sceAgcDriverRegisterOwner(uint32_t* owner_handle, const char* name) {
    if (owner_handle == nullptr) return InvalidArgument;
    std::string copied;
    if (!CopyName(name, copied)) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    return AddOwner(registry, std::move(copied), owner_handle);
}

// The default owner is created once, named "default"; later calls return the same handle.
int APS5_VABI sceAgcDriverRegisterDefaultOwner(uint32_t* owner_handle) {
    if (owner_handle == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    if (registry.defaultOwner && registry.owners.count(*registry.defaultOwner) != 0) {
        *owner_handle = *registry.defaultOwner;
        return 0;
    }
    uint32_t id = 0;
    AddOwner(registry, "default", &id);
    registry.defaultOwner = id;
    *owner_handle = id;
    return 0;
}

int APS5_VABI sceAgcDriverGetDefaultOwner(uint32_t* owner_handle) {
    if (owner_handle == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    if (!registry.defaultOwner || registry.owners.count(*registry.defaultOwner) == 0) return InvalidArgument;
    *owner_handle = *registry.defaultOwner;
    return 0;
}

int APS5_VABI sceAgcDriverRegisterResource(uint32_t* resource_handle, uint32_t owner_handle, const void* memory, size_t size, const char* name, uint32_t type, uint64_t user_data) {
    return AddResource(resource_handle, owner_handle, memory, size, name, type, user_data);
}

int APS5_VABI sceAgcDriverRegisterGdsResource(uint32_t* resource_handle, uint32_t owner_handle, uint32_t gds_offset, uint32_t gds_size, const char* name, uint32_t type, uint64_t user_data) {
    return AddResource(resource_handle, owner_handle, reinterpret_cast<const void*>(static_cast<uintptr_t>(gds_offset)), gds_size, name, type, user_data);
}

int APS5_VABI sceAgcDriverUnregisterResource(uint32_t resource_handle) {
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    return registry.resources.erase(resource_handle) != 0 ? 0 : InvalidArgument;
}

int APS5_VABI sceAgcDriverUnregisterAllResourcesForOwner(uint32_t owner_handle) {
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    if (registry.owners.find(owner_handle) == registry.owners.end()) return InvalidArgument;
    std::erase_if(registry.resources, [&](const auto& entry) { return entry.second.owner == owner_handle; });
    return 0;
}

int APS5_VABI sceAgcDriverUnregisterOwnerAndResources(uint32_t owner_handle) {
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    if (registry.owners.erase(owner_handle) == 0) return InvalidArgument;
    std::erase_if(registry.resources, [&](const auto& entry) { return entry.second.owner == owner_handle; });
    if (registry.defaultOwner == owner_handle) registry.defaultOwner.reset();
    return 0;
}

int APS5_VABI sceAgcDriverGetResourceRegistrationMaxNameLength(uint32_t* max_length) {
    if (max_length == nullptr) return InvalidArgument;
    *max_length = RESOURCE_REGISTRATION_MAX_NAME_LENGTH;
    return 0;
}

// The returned name points into the registry and stays valid until the owner is unregistered.
int APS5_VABI sceAgcDriverGetOwnerName(uint32_t owner_handle, const char** name) {
    if (name == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.owners.find(owner_handle);
    if (it == registry.owners.end()) return InvalidArgument;
    *name = it->second.name.c_str();
    return 0;
}

// The returned name points into the registry and stays valid until the resource is unregistered.
int APS5_VABI sceAgcDriverGetResourceName(uint32_t resource_handle, const char** name) {
    if (name == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.resources.find(resource_handle);
    if (it == registry.resources.end()) return InvalidArgument;
    *name = it->second.name.c_str();
    return 0;
}

int APS5_VABI sceAgcDriverGetResourceType(uint32_t resource_handle, uint32_t* type) {
    if (type == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.resources.find(resource_handle);
    if (it == registry.resources.end()) return InvalidArgument;
    *type = it->second.type;
    return 0;
}

int APS5_VABI sceAgcDriverGetResourceUserData(uint32_t resource_handle, uint64_t* user_data) {
    if (user_data == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.resources.find(resource_handle);
    if (it == registry.resources.end()) return InvalidArgument;
    *user_data = it->second.userData;
    return 0;
}

int APS5_VABI sceAgcDriverSetResourceUserData(uint32_t resource_handle, uint64_t user_data) {
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.resources.find(resource_handle);
    if (it == registry.resources.end()) return InvalidArgument;
    it->second.userData = user_data;
    return 0;
}

int APS5_VABI sceAgcDriverGetResourceBaseAddressAndSizeInBytes(uint32_t resource_handle, void** memory, size_t* size) {
    if (memory == nullptr || size == nullptr) return InvalidArgument;
    auto& registry = State();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.resources.find(resource_handle);
    if (it == registry.resources.end()) return InvalidArgument;
    *memory = const_cast<void*>(it->second.memory);
    *size = it->second.size;
    return 0;
}

int APS5_VABI sceAgcDriverGetResourceShaderGuid(uint32_t resource_handle, void* guid) {
    (void)resource_handle;
    (void)guid;
    return AgcDriver::Errors::ResourceRegistrationUnavailable;
}

int APS5_VABI sceAgcDriverFindResourcesPublic(const void* callback, void* user_data) {
    (void)callback;
    (void)user_data;
    return AgcDriver::Errors::ResourceRegistrationUnavailable;
}

int APS5_VABI sceAgcDriverRegisterWorkloadStream(uint32_t stream_id, const void* stream) {
    if (stream_id < WORKLOAD_STREAM_MIN_ID || stream_id > WORKLOAD_STREAM_MAX_ID) return AgcDriver::Errors::DriverInvalidValue;
    if (stream == nullptr) return AgcDriver::Errors::DriverInvalidArgument;
    std::lock_guard lock(g_workloadStreamLock);
    if ((g_workloadStreams & (1u << stream_id)) != 0) return AgcDriver::Errors::DriverInvalidValue;
    g_workloadStreams |= 1u << stream_id;
    return 0;
}

int APS5_VABI sceAgcDriverUnregisterWorkloadStream(uint32_t stream_id) {
    if (stream_id < WORKLOAD_STREAM_MIN_ID || stream_id > WORKLOAD_STREAM_MAX_ID) return AgcDriver::Errors::DriverInvalidValue;
    std::lock_guard lock(g_workloadStreamLock);
    g_workloadStreams &= ~(1u << stream_id);
    return 0;
}

}

APS5_EXPORT("X-Nm5KLREeg", sceAgcDriverRegisterOwner);
APS5_EXPORT("U9ueyEhSkF4", sceAgcDriverRegisterDefaultOwner);
APS5_EXPORT("F0ZXt5q0ZTA", sceAgcDriverGetDefaultOwner);
APS5_EXPORT("W5z4eZrjEas", sceAgcDriverRegisterResource);
APS5_EXPORT("emP3ckeS2uo", sceAgcDriverRegisterGdsResource);
APS5_EXPORT("pWLG7WOpVcw", sceAgcDriverUnregisterResource);
APS5_EXPORT("SCoAN5fYlUM", sceAgcDriverUnregisterAllResourcesForOwner);
APS5_EXPORT("ZLJk9r2+2Aw", sceAgcDriverUnregisterOwnerAndResources);
APS5_EXPORT("uJziRsODk1c", sceAgcDriverGetResourceRegistrationMaxNameLength);
APS5_EXPORT("LepGrgk77sM", sceAgcDriverGetOwnerName);
APS5_EXPORT("M9yBzRKkjPc", sceAgcDriverGetResourceName);
APS5_EXPORT("rI9lNAXPMIw", sceAgcDriverGetResourceType);
APS5_EXPORT("ls4jfY576lw", sceAgcDriverGetResourceUserData);
APS5_EXPORT("VOMSpd9+vxU", sceAgcDriverSetResourceUserData);
APS5_EXPORT("NghWEUXp1qM", sceAgcDriverGetResourceBaseAddressAndSizeInBytes);
APS5_EXPORT("mXn+K9E-wOA", sceAgcDriverGetResourceShaderGuid);
APS5_EXPORT("5l3IfCFJxBs", sceAgcDriverFindResourcesPublic);
APS5_EXPORT("3AyTaWcF-H8", sceAgcDriverRegisterWorkloadStream);
APS5_EXPORT("n5ElQVYsU1A", sceAgcDriverUnregisterWorkloadStream);
