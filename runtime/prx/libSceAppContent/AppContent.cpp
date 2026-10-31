// Native AppContent compatibility for the installed Silent Hill package.
//
// AppContent boot queries are local: the package is already installed, so
// add-on entitlement/download operations report the documented offline
// errors.  Temporary data uses the runtime's /temp0 alias and the title's
// param.json metadata.  This follows AnyPS5's semantics while keeping all
// host paths behind the guest mount resolver.
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/AppMetadata/include/AppMetadata.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace {
constexpr int kErrorParameter = static_cast<int>(0x80D90002);
constexpr int kErrorBusy = static_cast<int>(0x80D90003);
constexpr int kErrorNotMounted = static_cast<int>(0x80D90004);
constexpr int kErrorNotFound = static_cast<int>(0x80D90005);
constexpr int kErrorDrmNoEntitlement = static_cast<int>(0x80D90007);
constexpr std::uint32_t kSkuFlagId = 0;
constexpr std::int32_t kSkuFlagFull = 3;
constexpr char kTemporaryMount[] = "/temp0";
constexpr char kDownloadMount[] = "/download0";
constexpr std::uint32_t kFormatOption = 1;

struct AppContentAddcontInfo {
    NpUnifiedEntitlementLabel entitlement_label;
    std::uint32_t status;
};

struct TemporaryState {
    std::mutex mutex;
    std::filesystem::path directory = ResolvePath_nid_no_patch(kTemporaryMount);
    bool mounted = false;

    TemporaryState() { BlockPathAlias_nid_no_patch(kTemporaryMount); }
};

TemporaryState& Temporary() {
    static TemporaryState state;
    return state;
}

bool IsTemporaryMount(const AppContentMountPoint* mount) {
    return std::strncmp(mount->data, kTemporaryMount, sizeof(mount->data)) == 0;
}

void ClearDirectory(const std::filesystem::path& directory) {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        if (error) break;
        std::filesystem::remove_all(entry.path(), error);
        if (error) break;
    }
    if (error) throw std::filesystem::filesystem_error("AppContent: clearing directory", directory, error);
    RecordWrittenPath_nid_no_patch(directory);
}
}

extern "C" {

int APS5_VABI sceAppContentAppParamGetInt(std::uint32_t param_id, std::int32_t* value) {
    if (value == nullptr) return kErrorParameter;
    if (param_id == kSkuFlagId) {
        *value = kSkuFlagFull;
        return 0;
    }
    if (param_id >= 1 && param_id <= 4) {
        *value = GetAppUserDefinedParam_nid_postfix(param_id - 1);
        return 0;
    }
    return kErrorParameter;
}

int APS5_VABI sceAppContentDownloadDataGetAvailableSpaceKb(const AppContentMountPoint* mount_point,
                                                            std::size_t* available_space_kb) {
    if (available_space_kb == nullptr) return kErrorParameter;
    if (mount_point == nullptr || std::strncmp(mount_point->data, kDownloadMount, sizeof(mount_point->data)) != 0)
        APS5_INVALID_ARG_EX;
    const std::uint64_t quota_kb = GetAppDownloadDataSizeMiB_nid_postfix() * 1024U;
    if (quota_kb == 0) {
        *available_space_kb = 0;
        return 0;
    }
    const auto directory = ResolvePath_nid_no_patch(kDownloadMount);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) throw std::filesystem::filesystem_error("AppContent: creating download directory", directory, error);
    std::uint64_t used_kb = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(directory, error)) {
        if (error) break;
        if (entry.is_regular_file(error) && !error) used_kb += (entry.file_size(error) + 1023U) / 1024U;
        if (error) break;
    }
    if (error) throw std::filesystem::filesystem_error("AppContent: inspecting download directory", directory, error);
    const std::uint64_t host_kb = static_cast<std::uint64_t>(std::filesystem::space(directory, error).available / 1024U);
    if (error) throw std::filesystem::filesystem_error("AppContent: querying download space", directory, error);
    *available_space_kb = static_cast<std::size_t>(std::min(quota_kb - std::min(quota_kb, used_kb), host_kb));
    return 0;
}

int APS5_VABI sceAppContentInitialize(const AppContentInitParam* init_param, AppContentBootParam* boot_param) {
    (void)init_param;
    if (boot_param == nullptr) return kErrorParameter;
    (void)Temporary();
    std::memset(boot_param, 0, sizeof(*boot_param));
    return 0;
}

int APS5_VABI sceAppContentTemporaryDataMount2(std::uint32_t option, AppContentMountPoint* mount_point) {
    if (mount_point == nullptr || option > kFormatOption) return kErrorParameter;
    auto& state = Temporary();
    std::lock_guard lock(state.mutex);
    if (state.mounted) return kErrorBusy;
    std::error_code error;
    std::filesystem::create_directories(state.directory, error);
    if (error) throw std::filesystem::filesystem_error("AppContent: creating temporary directory", state.directory, error);
    if (option == kFormatOption) ClearDirectory(state.directory);
    AddPathAlias_nid_no_patch(kTemporaryMount, state.directory.string().c_str());
    state.mounted = true;
    std::memset(mount_point->data, 0, sizeof(mount_point->data));
    std::memcpy(mount_point->data, kTemporaryMount, sizeof(kTemporaryMount));
    return 0;
}

// The remaining helpers are needed by the title's ABI surface and keep the
// temporary mount lifecycle coherent even when only the four boot imports are
// exercised by a test.
int APS5_VABI sceAppContentTemporaryDataUnmount(const AppContentMountPoint* mount_point) {
    if (mount_point == nullptr) return kErrorParameter;
    auto& state = Temporary();
    std::lock_guard lock(state.mutex);
    if (!state.mounted || !IsTemporaryMount(mount_point)) return kErrorNotMounted;
    BlockPathAlias_nid_no_patch(kTemporaryMount);
    state.mounted = false;
    return 0;
}

int APS5_VABI sceAppContentTemporaryDataFormat(const AppContentMountPoint* mount_point) {
    if (mount_point == nullptr) return kErrorParameter;
    auto& state = Temporary();
    std::lock_guard lock(state.mutex);
    if (!state.mounted || !IsTemporaryMount(mount_point)) return kErrorNotMounted;
    ClearDirectory(state.directory);
    return 0;
}

int APS5_VABI sceAppContentTemporaryDataGetAvailableSpaceKb(const AppContentMountPoint* mount_point,
                                                             std::size_t* available_space_kb) {
    if (mount_point == nullptr || available_space_kb == nullptr) return kErrorParameter;
    auto& state = Temporary();
    std::lock_guard lock(state.mutex);
    if (!state.mounted || !IsTemporaryMount(mount_point)) return kErrorNotMounted;
    std::error_code error;
    *available_space_kb = static_cast<std::size_t>(std::filesystem::space(state.directory, error).available / 1024U);
    if (error) throw std::filesystem::filesystem_error("AppContent: querying temporary space", state.directory, error);
    return 0;
}

int APS5_VABI sceAppContentAddcontMount(std::uint32_t service_label, const NpUnifiedEntitlementLabel* entitlement_label,
                                        AppContentMountPoint* mount_point) {
    (void)service_label;
    if (entitlement_label == nullptr || mount_point == nullptr) return kErrorParameter;
    return kErrorNotFound;
}

int APS5_VABI sceAppContentAddcontUnmount(const AppContentMountPoint* mount_point) {
    if (mount_point == nullptr) return kErrorParameter;
    return kErrorNotFound;
}

int APS5_VABI sceAppContentDownloadDataFormat(const AppContentMountPoint* mount_point) {
    if (mount_point == nullptr) return kErrorParameter;
    if (std::strncmp(mount_point->data, kDownloadMount, sizeof(mount_point->data)) != 0) APS5_INVALID_ARG_EX;
    const auto directory = ResolvePath_nid_no_patch(kDownloadMount);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) throw std::filesystem::filesystem_error("AppContent: creating download directory", directory, error);
    ClearDirectory(directory);
    return 0;
}

int APS5_VABI sceAppContentGetAddcontInfo(std::uint32_t service_label, const NpUnifiedEntitlementLabel* entitlement_label,
                                          AppContentAddcontInfo* info) {
    (void)service_label;
    if (entitlement_label == nullptr || info == nullptr) return kErrorParameter;
    return kErrorDrmNoEntitlement;
}

int APS5_VABI sceAppContentGetAddcontInfoList(std::uint32_t service_label, AppContentAddcontInfo* list,
                                              std::uint32_t list_num, std::uint32_t* hit_num) {
    (void)service_label;
    if ((list == nullptr || list_num == 0) && hit_num == nullptr) return kErrorParameter;
    if (hit_num != nullptr) *hit_num = 0;
    return 0;
}

int APS5_VABI sceAppContentAddcontEnqueueDownload(std::uint32_t service_label,
                                                  const NpUnifiedEntitlementLabel* entitlement_label) {
    (void)service_label;
    if (entitlement_label == nullptr) return kErrorParameter;
    return kErrorNotFound;
}

int APS5_VABI sceAppContentAddcontDelete(std::uint32_t service_label,
                                         const NpUnifiedEntitlementLabel* entitlement_label) {
    (void)service_label;
    if (entitlement_label == nullptr) return kErrorParameter;
    return kErrorNotFound;
}

}
