#include "minitest.hpp"

#include <cstddef>
#include <cstdint>

struct NpUniversalDataSystemInitParam {
    std::size_t size;
    std::size_t pool_size;
};
struct EventPropertyObject;
struct EventPropertyArray;
struct Event;

extern "C" {
int NpUniversalDataSystemInitialize_nid_postfix(const NpUniversalDataSystemInitParam*);
int NpUniversalDataSystemCreateContext_nid_postfix(int*, int, std::uint32_t, std::uint64_t);
int NpUniversalDataSystemCreateHandle_nid_postfix(int*);
int NpUniversalDataSystemDestroyHandle_nid_postfix(int);
int NpUniversalDataSystemAbortHandle_nid_postfix(int);
int NpUniversalDataSystemCreateEvent_nid_postfix(const char*, const EventPropertyObject*, Event**,
                                                 EventPropertyObject**);
int NpUniversalDataSystemPostEvent_nid_postfix(int, int, const void*, std::uint64_t);
int NpUniversalDataSystemDestroyEvent_nid_postfix(Event*);
int NpUniversalDataSystemRegisterContext_nid_postfix(int, int, std::uint64_t);
int NpUniversalDataSystemDestroyContext_nid_postfix(int);
int NpUniversalDataSystemCreateEventPropertyObject_nid_postfix(EventPropertyObject**);
int NpUniversalDataSystemDestroyEventPropertyObject_nid_postfix(EventPropertyObject*);
int NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix(EventPropertyObject*, const char*, const char*);
int NpUniversalDataSystemEventPropertyObjectSetInt32_nid_postfix(EventPropertyObject*, const char*, std::int32_t);
int NpUniversalDataSystemEventPropertyObjectSetUInt32_nid_postfix(EventPropertyObject*, const char*, std::uint32_t);
int NpUniversalDataSystemEventPropertyObjectSetInt64_nid_postfix(EventPropertyObject*, const char*, std::int64_t);
int NpUniversalDataSystemEventPropertyObjectSetUInt64_nid_postfix(EventPropertyObject*, const char*, std::uint64_t);
int NpUniversalDataSystemEventPropertyObjectSetFloat32_nid_postfix(EventPropertyObject*, const char*, float);
int NpUniversalDataSystemEventPropertyObjectSetFloat64_nid_postfix(EventPropertyObject*, const char*, double);
int NpUniversalDataSystemEventPropertyObjectSetBool_nid_postfix(EventPropertyObject*, const char*, bool);
int NpUniversalDataSystemEventPropertyObjectSetObject_nid_postfix(EventPropertyObject*, const char*, const EventPropertyObject*, EventPropertyObject**);
int NpUniversalDataSystemEventPropertyObjectSetArray_nid_postfix(EventPropertyObject*, const char*, const EventPropertyArray*, EventPropertyArray**);
int NpUniversalDataSystemCreateEventPropertyArray_nid_postfix(EventPropertyArray**);
int NpUniversalDataSystemDestroyEventPropertyArray_nid_postfix(EventPropertyArray*);
int NpUniversalDataSystemEventPropertyArraySetString_nid_postfix(EventPropertyArray*, const char*);
int NpUniversalDataSystemEventPropertyArraySetFloat32_nid_postfix(EventPropertyArray*, float);
int NpUniversalDataSystemEventPropertyArraySetBool_nid_postfix(EventPropertyArray*, bool);
int NpUniversalDataSystemEventPropertyArraySetObject_nid_postfix(EventPropertyArray*, const EventPropertyObject*, EventPropertyObject**);
int NpUniversalDataSystemEventPropertyArraySetArray_nid_postfix(EventPropertyArray*, const EventPropertyArray*, EventPropertyArray**);
int NpUniversalDataSystemTerminate_nid_postfix();
bool NpUniversalDataSystemIsInitialized_nid_no_patch();
std::size_t NpUniversalDataSystemContextCount_nid_no_patch();
std::size_t NpUniversalDataSystemObjectPropertyCount_nid_no_patch(const EventPropertyObject*);
std::size_t NpUniversalDataSystemArraySize_nid_no_patch(const EventPropertyArray*);
}

TEST(np_universal_offline_event_lifecycle) {
    constexpr int kInvalidArgument = -2141900542;
    constexpr int kInvalidContext = static_cast<int>(0x80553104);
    constexpr int kInvalidUser = static_cast<int>(0x8055310a);
    constexpr int kNotRegistered = static_cast<int>(0x80553120);
    constexpr int kAlreadyRegistered = static_cast<int>(0x80553121);

    CHECK(!NpUniversalDataSystemIsInitialized_nid_no_patch());
    CHECK(NpUniversalDataSystemInitialize_nid_postfix(nullptr) == kInvalidArgument);

    NpUniversalDataSystemInitParam init{sizeof(NpUniversalDataSystemInitParam), 64 * 1024};
    CHECK(NpUniversalDataSystemInitialize_nid_postfix(&init) == 0);
    CHECK(NpUniversalDataSystemIsInitialized_nid_no_patch());

    int context = 0;
    CHECK(NpUniversalDataSystemCreateContext_nid_postfix(nullptr, 0, 0, 0) == kInvalidArgument);
    CHECK(NpUniversalDataSystemCreateContext_nid_postfix(&context, -1, 0, 0) == kInvalidUser);
    CHECK(NpUniversalDataSystemCreateContext_nid_postfix(&context, 1, 7, 1) == kInvalidArgument);
    CHECK(NpUniversalDataSystemCreateContext_nid_postfix(&context, 1, 7, 0) == 0);
    CHECK(NpUniversalDataSystemContextCount_nid_no_patch() == 1);

    int handle = 0;
    CHECK(NpUniversalDataSystemCreateHandle_nid_postfix(nullptr) == kInvalidArgument);
    CHECK(NpUniversalDataSystemCreateHandle_nid_postfix(&handle) == 0);
    CHECK(handle == 1);
    CHECK(NpUniversalDataSystemAbortHandle_nid_postfix(handle) == 0);

    EventPropertyObject* object = nullptr;
    CHECK(NpUniversalDataSystemCreateEventPropertyObject_nid_postfix(nullptr) == kInvalidArgument);
    CHECK(NpUniversalDataSystemCreateEventPropertyObject_nid_postfix(&object) == 0);
    CHECK(NpUniversalDataSystemObjectPropertyCount_nid_no_patch(object) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix(nullptr, "k", "v") == kInvalidArgument);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix(object, "s", "v") == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetInt32_nid_postfix(object, "i32", -4) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetUInt32_nid_postfix(object, "u32", 4) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetInt64_nid_postfix(object, "i64", -8) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetUInt64_nid_postfix(object, "u64", 8) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetFloat32_nid_postfix(object, "f32", 1.25f) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetFloat64_nid_postfix(object, "f64", 2.5) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetBool_nid_postfix(object, "b", true) == 0);
    CHECK(NpUniversalDataSystemObjectPropertyCount_nid_no_patch(object) == 8);

    EventPropertyArray* array = nullptr;
    CHECK(NpUniversalDataSystemCreateEventPropertyArray_nid_postfix(&array) == 0);
    CHECK(NpUniversalDataSystemEventPropertyArraySetString_nid_postfix(array, "a") == 0);
    CHECK(NpUniversalDataSystemEventPropertyArraySetFloat32_nid_postfix(array, 1.0f) == 0);
    CHECK(NpUniversalDataSystemEventPropertyArraySetBool_nid_postfix(array, false) == 0);
    CHECK(NpUniversalDataSystemEventPropertyArraySetObject_nid_postfix(array, object, nullptr) == 0);
    CHECK(NpUniversalDataSystemEventPropertyArraySetArray_nid_postfix(array, array, nullptr) == 0);
    CHECK(NpUniversalDataSystemArraySize_nid_no_patch(array) == 5);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetArray_nid_postfix(object, "array", array, nullptr) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetObject_nid_postfix(object, "object", object, nullptr) == 0);
    CHECK(NpUniversalDataSystemObjectPropertyCount_nid_no_patch(object) == 10);

    Event* event = nullptr;
    EventPropertyObject* event_properties = nullptr;
    CHECK(NpUniversalDataSystemCreateEvent_nid_postfix(nullptr, nullptr, &event, nullptr) == kInvalidArgument);
    CHECK(NpUniversalDataSystemCreateEvent_nid_postfix("offline_event", object, &event, &event_properties) == 0);
    CHECK(event != nullptr && event_properties != nullptr);
    CHECK(NpUniversalDataSystemPostEvent_nid_postfix(context, handle, event, 0) == kNotRegistered);
    CHECK(NpUniversalDataSystemRegisterContext_nid_postfix(context, handle, 1) == kInvalidArgument);
    CHECK(NpUniversalDataSystemRegisterContext_nid_postfix(context, handle, 0) == 0);
    CHECK(NpUniversalDataSystemRegisterContext_nid_postfix(context, handle, 0) == kAlreadyRegistered);
    CHECK(NpUniversalDataSystemPostEvent_nid_postfix(context, handle, event, 0) == 0);
    CHECK(NpUniversalDataSystemPostEvent_nid_postfix(999, handle, event, 0) == kInvalidContext);

    CHECK(NpUniversalDataSystemDestroyEvent_nid_postfix(event) == 0);
    CHECK(NpUniversalDataSystemDestroyEventPropertyObject_nid_postfix(object) == 0);
    CHECK(NpUniversalDataSystemDestroyEventPropertyArray_nid_postfix(array) == 0);
    CHECK(NpUniversalDataSystemDestroyContext_nid_postfix(context) == 0);
    CHECK(NpUniversalDataSystemDestroyContext_nid_postfix(context) == kInvalidContext);
    CHECK(NpUniversalDataSystemDestroyHandle_nid_postfix(handle) == 0);
    CHECK(NpUniversalDataSystemTerminate_nid_postfix() == 0);
    CHECK(!NpUniversalDataSystemIsInitialized_nid_no_patch());
    CHECK(NpUniversalDataSystemContextCount_nid_no_patch() == 0);
}
