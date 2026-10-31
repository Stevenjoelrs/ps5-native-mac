#include "prx/libc/include/General.hpp"
#include "prx/libSceNpTrophy2/TrophyStore.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

// Silent Hill imports the event/property half of libSceNpUniversalDataSystem.
// Offline console: nothing is sent to PSN. A posted event on a registered
// context is handed to the local trophy store (prx/libSceNpTrophy2/TrophyStore.hpp),
// which is how a PS5 title earns trophies: "_UnlockTrophy" / "_UpdateTrophyProgress"
// events and the title's udsNN.ucp stat rules (KytyPS5 libTrophy/trophies.cpp
// @16a7fe6 does the same). The signatures and NIDs mirror Kyty's registration.

namespace {

constexpr int kInvalidArgument = -2141900542; // 0x80553102
constexpr int kInvalidContext = static_cast<int>(0x80553104);
constexpr int kContextExceedsMax = static_cast<int>(0x80553105);
constexpr int kInvalidUser = static_cast<int>(0x8055310a);
constexpr int kNotRegistered = static_cast<int>(0x80553120);
constexpr int kAlreadyRegistered = static_cast<int>(0x80553121);

struct EventPropertyArray;

using PropertyValue = std::variant<std::monostate, std::string, std::int32_t, std::uint32_t,
                                   std::int64_t, std::uint64_t, float, double, bool,
                                   std::vector<std::uint8_t>, void*, EventPropertyArray*>;

struct EventPropertyObject {
    std::unordered_map<std::string, PropertyValue> values;
};

struct EventPropertyArray {
    std::vector<PropertyValue> values;
};

struct Event {
    std::string name;
    EventPropertyObject properties;
};

struct Context {
    int user_id;
    std::uint32_t service_label;
    bool registered = false;
};

std::mutex g_mutex;
bool g_initialized = false;
std::unordered_map<int, Context> g_contexts;
int g_next_context = 1;

void ClearState() {
    g_contexts.clear();
    g_next_context = 1;
    g_initialized = false;
}

template <typename T>
int CheckObject(T* object, const char* key) {
    return object != nullptr && key != nullptr ? 0 : kInvalidArgument;
}

template <typename T>
int CheckArray(T* array) {
    return array != nullptr ? 0 : kInvalidArgument;
}

} // namespace

extern "C" {

struct NpUniversalDataSystemInitParam {
    std::size_t size;
    std::size_t pool_size;
};

int APS5_VABI NpUniversalDataSystemInitialize_nid_postfix(
    const NpUniversalDataSystemInitParam* param) {
    if (param == nullptr) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    g_initialized = true;
    g_contexts.clear();
    g_next_context = 1;
    return 0;
}

int APS5_VABI NpUniversalDataSystemCreateContext_nid_postfix(
    int* context, int user_id, std::uint32_t service_label, std::uint64_t options) {
    if (context == nullptr || options != 0) return kInvalidArgument;
    if (user_id < 0) return kInvalidUser;
    std::lock_guard lock(g_mutex);
    if (g_contexts.size() >= 8) return kContextExceedsMax;
    const int id = g_next_context++;
    g_contexts.emplace(id, Context{user_id, service_label, false});
    *context = id;
    return 0;
}

int APS5_VABI NpUniversalDataSystemCreateHandle_nid_postfix(int* handle) {
    if (handle == nullptr) return kInvalidArgument;
    *handle = 1; // one deterministic offline queue
    return 0;
}

int APS5_VABI NpUniversalDataSystemDestroyHandle_nid_postfix(int handle) {
    (void)handle;
    return 0;
}

int APS5_VABI NpUniversalDataSystemAbortHandle_nid_postfix(int handle) {
    (void)handle;
    return 0;
}

int APS5_VABI NpUniversalDataSystemCreateEvent_nid_postfix(
    const char* event_name, const EventPropertyObject* prop, Event** new_event,
    EventPropertyObject** prop_ptr) {
    if (event_name == nullptr || new_event == nullptr) return kInvalidArgument;
    auto* event = new Event;
    event->name = event_name;
    if (prop != nullptr) event->properties = *prop;
    *new_event = event;
    if (prop_ptr != nullptr) *prop_ptr = &event->properties;
    return 0;
}

int APS5_VABI NpUniversalDataSystemPostEvent_nid_postfix(
    int context, int handle, const void* event, std::uint64_t options) {
    (void)handle;
    (void)options;
    if (event == nullptr) return kInvalidArgument;
    int user_id = 0;
    std::uint32_t service_label = 0;
    {
        std::lock_guard lock(g_mutex);
        const auto it = g_contexts.find(context);
        if (it == g_contexts.end()) return kInvalidContext;
        if (!it->second.registered) return kNotRegistered;
        user_id = it->second.user_id;
        service_label = it->second.service_label;
    }
    // Top-level integer properties, with the setter kind (the trophy rules match uint32 / uint64 stats
    // exactly, and "_trophy_id" may come from any integer setter).
    const auto* posted = static_cast<const Event*>(event);
    rt::trophy::UdsIntegers ints;
    for (const auto& [key, value] : posted->properties.values) {
        using Kind = rt::trophy::UdsInteger::Kind;
        if (const auto* v = std::get_if<std::int32_t>(&value)) {
            ints.emplace(key, rt::trophy::UdsInteger{Kind::Int32, static_cast<std::uint32_t>(*v)});
        } else if (const auto* v = std::get_if<std::uint32_t>(&value)) {
            ints.emplace(key, rt::trophy::UdsInteger{Kind::UInt32, *v});
        } else if (const auto* v = std::get_if<std::int64_t>(&value)) {
            ints.emplace(key, rt::trophy::UdsInteger{Kind::Int64, static_cast<std::uint64_t>(*v)});
        } else if (const auto* v = std::get_if<std::uint64_t>(&value)) {
            ints.emplace(key, rt::trophy::UdsInteger{Kind::UInt64, *v});
        }
    }
    // Called without g_mutex: an unlock runs the title's sceNpTrophy2 callback on this thread.
    if (!rt::trophy::PostUdsEvent(user_id, service_label, posted->name, ints)) return kInvalidArgument;
    return 0;
}

int APS5_VABI NpUniversalDataSystemDestroyEvent_nid_postfix(Event* event) {
    delete event;
    return 0;
}

int APS5_VABI NpUniversalDataSystemRegisterContext_nid_postfix(
    int context, int handle, std::uint64_t options) {
    (void)handle;
    if (options != 0) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    const auto it = g_contexts.find(context);
    if (it == g_contexts.end()) return kInvalidContext;
    if (it->second.registered) return kAlreadyRegistered;
    it->second.registered = true;
    return 0;
}

int APS5_VABI NpUniversalDataSystemDestroyContext_nid_postfix(int context) {
    std::lock_guard lock(g_mutex);
    return g_contexts.erase(context) != 0 ? 0 : kInvalidContext;
}

int APS5_VABI NpUniversalDataSystemCreateEventPropertyObject_nid_postfix(
    EventPropertyObject** new_object) {
    if (new_object == nullptr) return kInvalidArgument;
    *new_object = new EventPropertyObject;
    return 0;
}

int APS5_VABI NpUniversalDataSystemDestroyEventPropertyObject_nid_postfix(
    EventPropertyObject* object) {
    delete object;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix(
    EventPropertyObject* object, const char* key, const char* value) {
    if (CheckObject(object, key) != 0 || value == nullptr) return kInvalidArgument;
    object->values[key] = std::string(value);
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetInt32_nid_postfix(
    EventPropertyObject* object, const char* key, std::int32_t value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetUInt32_nid_postfix(
    EventPropertyObject* object, const char* key, std::uint32_t value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetInt64_nid_postfix(
    EventPropertyObject* object, const char* key, std::int64_t value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetUInt64_nid_postfix(
    EventPropertyObject* object, const char* key, std::uint64_t value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetFloat32_nid_postfix(
    EventPropertyObject* object, const char* key, float value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetFloat64_nid_postfix(
    EventPropertyObject* object, const char* key, double value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetBool_nid_postfix(
    EventPropertyObject* object, const char* key, bool value) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = value;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetObject_nid_postfix(
    EventPropertyObject* object, const char* key, const EventPropertyObject* value,
    EventPropertyObject** value_ptr) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = const_cast<EventPropertyObject*>(value);
    if (value_ptr != nullptr) {
        *value_ptr = value != nullptr ? const_cast<EventPropertyObject*>(value)
                                      : new EventPropertyObject;
    }
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyObjectSetArray_nid_postfix(
    EventPropertyObject* object, const char* key, const EventPropertyArray* value,
    EventPropertyArray** value_ptr) {
    if (CheckObject(object, key) != 0) return kInvalidArgument;
    object->values[key] = const_cast<EventPropertyArray*>(value);
    if (value_ptr != nullptr) {
        *value_ptr = value != nullptr ? const_cast<EventPropertyArray*>(value)
                                      : new EventPropertyArray;
    }
    return 0;
}

int APS5_VABI NpUniversalDataSystemCreateEventPropertyArray_nid_postfix(
    EventPropertyArray** new_array) {
    if (new_array == nullptr) return kInvalidArgument;
    *new_array = new EventPropertyArray;
    return 0;
}

int APS5_VABI NpUniversalDataSystemDestroyEventPropertyArray_nid_postfix(
    EventPropertyArray* array) {
    delete array;
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyArraySetString_nid_postfix(
    EventPropertyArray* array, const char* value) {
    if (CheckArray(array) != 0 || value == nullptr) return kInvalidArgument;
    array->values.emplace_back(std::string(value));
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyArraySetFloat32_nid_postfix(
    EventPropertyArray* array, float value) {
    if (CheckArray(array) != 0) return kInvalidArgument;
    array->values.emplace_back(value);
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyArraySetBool_nid_postfix(
    EventPropertyArray* array, bool value) {
    if (CheckArray(array) != 0) return kInvalidArgument;
    array->values.emplace_back(value);
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyArraySetObject_nid_postfix(
    EventPropertyArray* array, const EventPropertyObject* value,
    EventPropertyObject** value_ptr) {
    if (CheckArray(array) != 0) return kInvalidArgument;
    array->values.emplace_back(const_cast<EventPropertyObject*>(value));
    if (value_ptr != nullptr) {
        *value_ptr = value != nullptr ? const_cast<EventPropertyObject*>(value)
                                      : new EventPropertyObject;
    }
    return 0;
}

int APS5_VABI NpUniversalDataSystemEventPropertyArraySetArray_nid_postfix(
    EventPropertyArray* array, const EventPropertyArray* value,
    EventPropertyArray** value_ptr) {
    if (CheckArray(array) != 0) return kInvalidArgument;
    array->values.emplace_back(const_cast<EventPropertyArray*>(value));
    if (value_ptr != nullptr) {
        *value_ptr = value != nullptr ? const_cast<EventPropertyArray*>(value)
                                      : new EventPropertyArray;
    }
    return 0;
}

int APS5_VABI NpUniversalDataSystemTerminate_nid_postfix() {
    std::lock_guard lock(g_mutex);
    ClearState();
    return 0;
}

// Host-only observations used by tests and diagnostics; these symbols are not
// published through APS5_EXPORT and therefore are invisible to guest imports.
bool NpUniversalDataSystemIsInitialized_nid_no_patch() {
    std::lock_guard lock(g_mutex);
    return g_initialized;
}

std::size_t NpUniversalDataSystemContextCount_nid_no_patch() {
    std::lock_guard lock(g_mutex);
    return g_contexts.size();
}

std::size_t NpUniversalDataSystemObjectPropertyCount_nid_no_patch(
    const EventPropertyObject* object) {
    return object == nullptr ? 0 : object->values.size();
}

std::size_t NpUniversalDataSystemArraySize_nid_no_patch(const EventPropertyArray* array) {
    return array == nullptr ? 0 : array->values.size();
}

} // extern "C"

APS5_EXPORT("0+l4QSWCM4E", NpUniversalDataSystemEventPropertyArraySetBool_nid_postfix);
APS5_EXPORT("47UAEuQl+iI", NpUniversalDataSystemTerminate_nid_postfix);
APS5_EXPORT("4Fu8tHW+u-k", NpUniversalDataSystemEventPropertyObjectSetFloat64_nid_postfix);
APS5_EXPORT("4llLk7YJRTE", NpUniversalDataSystemEventPropertyArraySetString_nid_postfix);
APS5_EXPORT("56QLTqx911s", NpUniversalDataSystemEventPropertyObjectSetInt64_nid_postfix);
APS5_EXPORT("5zBnau1uIEo", NpUniversalDataSystemCreateContext_nid_postfix);
APS5_EXPORT("74ASEqxSnkM", NpUniversalDataSystemEventPropertyObjectSetObject_nid_postfix);
APS5_EXPORT("AUIHb7jUX3I", NpUniversalDataSystemDestroyHandle_nid_postfix);
APS5_EXPORT("AzD4irAcKE4", NpUniversalDataSystemEventPropertyObjectSetUInt32_nid_postfix);
APS5_EXPORT("CzkKf7ahIyU", NpUniversalDataSystemPostEvent_nid_postfix);
APS5_EXPORT("Fidd8vWgyVE", NpUniversalDataSystemEventPropertyObjectSetBool_nid_postfix);
APS5_EXPORT("Hm7qubT3b70", NpUniversalDataSystemCreateEventPropertyArray_nid_postfix);
APS5_EXPORT("JmgwKm96Lq4", NpUniversalDataSystemEventPropertyArraySetFloat32_nid_postfix);
APS5_EXPORT("MfDb+4Nln64", NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix);
APS5_EXPORT("W-0xwY0ZMjw", NpUniversalDataSystemDestroyEventPropertyArray_nid_postfix);
APS5_EXPORT("Wxbg5x3pTXA", NpUniversalDataSystemEventPropertyObjectSetArray_nid_postfix);
APS5_EXPORT("XY14n3jNIpE", NpUniversalDataSystemEventPropertyArraySetObject_nid_postfix);
APS5_EXPORT("YE4dbtbz6OE", NpUniversalDataSystemEventPropertyObjectSetInt32_nid_postfix);
APS5_EXPORT("hT0IAEvN+M0", NpUniversalDataSystemCreateHandle_nid_postfix);
APS5_EXPORT("jZCqWFgMehE", NpUniversalDataSystemAbortHandle_nid_postfix);
APS5_EXPORT("kKUH0Viib3c", NpUniversalDataSystemDestroyEventPropertyObject_nid_postfix);
APS5_EXPORT("lbPlT4+QVcE", NpUniversalDataSystemEventPropertyObjectSetFloat32_nid_postfix);
APS5_EXPORT("p+GcLqwpL9M", NpUniversalDataSystemCreateEvent_nid_postfix);
APS5_EXPORT("rdi9BAfDLq8", NpUniversalDataSystemEventPropertyArraySetArray_nid_postfix);
APS5_EXPORT("s6W4Zl4Slgk", NpUniversalDataSystemCreateEventPropertyObject_nid_postfix);
APS5_EXPORT("sjaobBgqeB4", NpUniversalDataSystemInitialize_nid_postfix);
APS5_EXPORT("tpFJ8LIKvPw", NpUniversalDataSystemRegisterContext_nid_postfix);
APS5_EXPORT("wB7IWzGp2v0", NpUniversalDataSystemDestroyContext_nid_postfix);
APS5_EXPORT("wG+84pnNIuo", NpUniversalDataSystemDestroyEvent_nid_postfix);
APS5_EXPORT("xvsP5Yz6FmY", NpUniversalDataSystemEventPropertyObjectSetUInt64_nid_postfix);
