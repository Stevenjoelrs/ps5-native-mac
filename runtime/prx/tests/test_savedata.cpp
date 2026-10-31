// libSceSaveData: mount/create/open lifecycle on the host file system, params, icons, search order,
// delete, transactions and save-data memory. Every save lands below the test GuestFs `savedata` root.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "SceTypes.hpp"
#include "guest_fs.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libSceSaveData/SaveData.hpp"

extern "C" {
int SaveDataInitialize3_nid_postfix(const void*);
int SaveDataTerminate_nid_postfix();
int SaveDataMount3_nid_postfix(const SaveDataMount3*, SaveDataMountResult*);
int SaveDataUmount2_nid_postfix(std::uint32_t, const SaveDataMountPoint*);
int SaveDataDelete_nid_postfix(const SaveDataDelete*);
int SaveDataDirNameSearch_nid_postfix(const SaveDataDirNameSearchCond*, SaveDataDirNameSearchResult*);
int SaveDataSetParam_nid_postfix(const SaveDataMountPoint*, std::uint32_t, const void*, std::size_t);
int SaveDataGetParam_nid_postfix(const SaveDataMountPoint*, std::uint32_t, void*, std::size_t, std::size_t*);
int SaveDataSaveIcon_nid_postfix(const SaveDataMountPoint*, const SaveDataIcon*);
int SaveDataLoadIcon_nid_postfix(const SaveDataMountPoint*, SaveDataIcon*);
int SaveDataGetMountInfo_nid_postfix(const SaveDataMountPoint*, SaveDataMountInfo*);
int SaveDataCreateTransactionResource_nid_postfix(std::uint32_t);
int SaveDataDeleteTransactionResource_nid_postfix(std::int32_t);
int SaveDataPrepare_nid_postfix(const SaveDataMountPoint*, const SaveDataPrepareParam*);
int SaveDataCommit_nid_postfix(const SaveDataCommitParam*);
int SaveDataSetupSaveDataMemory2_nid_postfix(const SaveDataMemorySetup2*, SaveDataMemorySetupResult*);
int SaveDataGetSaveDataMemory2_nid_postfix(SaveDataMemoryGet2*);
int SaveDataSetSaveDataMemory2_nid_postfix(const SaveDataMemorySet2*);
int SaveDataSyncSaveDataMemory_nid_postfix(const void*);
int SaveDataBackup_nid_postfix(const SaveDataBackup*);
int SaveDataGetEventResult_nid_postfix(const void*, SaveDataEvent*);
}

NID_POINTER(g_saveDataBackupByNid, "z1JA8-iJt3k");  // sceSaveDataBackup (REVIEW_MEDIA S4)

namespace {
constexpr int kParameter = static_cast<int>(0x809F0000);
constexpr int kNotInitialized = static_cast<int>(0x809F0001);
constexpr int kBusy = static_cast<int>(0x809F0003);
constexpr int kNotMounted = static_cast<int>(0x809F0004);
constexpr int kExists = static_cast<int>(0x809F0007);
constexpr int kNotFound = static_cast<int>(0x809F0008);
constexpr int kMemoryNotReady = static_cast<int>(0x809F0012);
constexpr int kInvalidIcon = static_cast<int>(0x809F0024);
constexpr std::uint32_t RDONLY = 1, RDWR = 2, CREATE = 4, CREATE2 = 32;

SceSaveDataDirName Dir(const char* name) {
    SceSaveDataDirName d{};
    std::snprintf(d.data, sizeof(d.data), "%s", name);
    return d;
}

int Mount(int user, const SceSaveDataDirName& dir, std::uint32_t mode, SaveDataMountResult* result, std::uint64_t blocks = 0) {
    SaveDataMount3 m{};
    m.user_id = user;
    m.dir_name = &dir;
    m.mount_mode = mode;
    m.blocks = blocks;
    return SaveDataMount3_nid_postfix(&m, result);
}

std::filesystem::path SaveRoot(int user) { return prxtest::EnsureGuestFs().savedata / std::to_string(user) / "TEST00000"; }
}  // namespace

TEST(savedata_requires_initialize) {
    prxtest::EnsureGuestFs();
    const int sig = minitest::ChildSignal([] {
        const auto dir = Dir("SLOT0");
        SaveDataMountResult r{};
        if (Mount(1, dir, RDWR | CREATE, &r) != kNotInitialized) std::abort();
        if (SaveDataTerminate_nid_postfix() != kNotInitialized) std::abort();
        if (SaveDataInitialize3_nid_postfix(nullptr) != 0) std::abort();
        if (SaveDataTerminate_nid_postfix() != 0) std::abort();
    });
    CHECK(sig == 0);
}

TEST(savedata_mount_create_write_reopen) {
    const auto& gfs = prxtest::EnsureGuestFs();
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    const auto dir = Dir("SLOT0");
    SaveDataMountResult r{};
    CHECK(Mount(101, dir, RDWR, &r) == kNotFound);                 // open of a missing save
    CHECK(Mount(101, dir, RDWR | CREATE, &r, 200) == 0);
    CHECK(r.mount_status == 1u && std::strncmp(r.mount_point.data, "/savedata", 9) == 0);
    // The title writes through the guest mount point; the bytes land below the configured savedata root.
    const std::string guestFile = std::string(r.mount_point.data) + "/game.sav";
    const auto host = ResolvePath_nid_no_patch(guestFile.c_str());
    CHECK(host == SaveRoot(101) / "SLOT0" / "game.sav");
    std::ofstream(host, std::ios::binary) << "progress=7";
    CHECK(Mount(101, dir, RDWR, &r) == kBusy);                     // already mounted
    SaveDataMountInfo info{};
    CHECK(SaveDataGetMountInfo_nid_postfix(&r.mount_point, &info) == 0);
    CHECK(info.blocks == 200 && info.free_blocks == 199);
    CHECK(SaveDataTerminate_nid_postfix() == kBusy);               // last init with a mount open
    CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == 0);
    CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == kNotMounted);
    CHECK(Mount(101, dir, RDWR | CREATE, &r) == kExists);
    SaveDataMountResult again{};
    CHECK(Mount(101, dir, RDONLY, &again) == 0 && again.mount_status == 0u);
    std::ifstream in(ResolvePath_nid_no_patch((std::string(again.mount_point.data) + "/game.sav").c_str()));
    std::string text;
    in >> text;
    CHECK(text == "progress=7");
    CHECK(SaveDataUmount2_nid_postfix(0, &again.mount_point) == 0);
    // CREATE2 opens an existing save, creating it only when missing.
    CHECK(Mount(101, dir, RDWR | CREATE2, &r) == 0 && r.mount_status == 0u);
    CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == 0);
    // Bad modes and names.
    CHECK(Mount(101, dir, CREATE, &r) == kParameter);              // neither RDONLY nor RDWR
    CHECK(Mount(101, dir, RDONLY | RDWR, &r) == kParameter);
    CHECK(Mount(101, Dir(".."), RDWR | CREATE, &r) == kParameter);
    CHECK(Mount(101, Dir("a/b"), RDWR | CREATE, &r) == kParameter);
    CHECK(Mount(101, dir, RDWR | CREATE2, &r, 10) == 0);           // blocks only checked on creation
    CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == 0);
    CHECK(Mount(101, Dir("NEW"), RDWR | CREATE, &r, 10) == kParameter);  // below BLOCKS_MIN
    CHECK(SaveDataMount3_nid_postfix(nullptr, &r) == kParameter);
    CHECK(std::filesystem::is_directory(gfs.savedata / "101" / "TEST00000" / "SLOT0"));
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

TEST(savedata_ps5_system_create2_request) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    const auto dir = Dir("System48");
    SaveDataMountResult result{};
    CHECK(Mount(108, dir, CREATE2, &result, 48) == 0);
    SaveDataMountInfo info{};
    CHECK(SaveDataGetMountInfo_nid_postfix(&result.mount_point, &info) == 0);
    CHECK(info.blocks == 48);
    CHECK(SaveDataUmount2_nid_postfix(0, &result.mount_point) == 0);
    CHECK(Mount(108, dir, CREATE2, &result, 48) == 0);
    CHECK(result.mount_status == 0);
    CHECK(SaveDataUmount2_nid_postfix(0, &result.mount_point) == 0);
    CHECK(Mount(108, Dir("TooLarge"), CREATE2, &result, 32769) == kParameter);
    CHECK(Mount(108, Dir("TooSmall"), CREATE2, &result, 10) == kParameter);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

TEST(savedata_params_icon_and_search) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    const char* names[3] = {"SAVE_B", "SAVE_A", "OTHER"};
    const std::uint32_t userParams[3] = {5, 9, 1};
    for (int i = 0; i < 3; ++i) {
        const auto dir = Dir(names[i]);
        SaveDataMountResult r{};
        CHECK(Mount(102, dir, RDWR | CREATE, &r) == 0);
        CHECK(SaveDataSetParam_nid_postfix(&r.mount_point, 1, names[i], std::strlen(names[i]) + 1) == 0);
        CHECK(SaveDataSetParam_nid_postfix(&r.mount_point, 4, &userParams[i], sizeof(userParams[i])) == 0);
        char title[128]{};
        std::size_t got = 0;
        CHECK(SaveDataGetParam_nid_postfix(&r.mount_point, 1, title, sizeof(title), &got) == 0);
        CHECK(got == 128 && std::strcmp(title, names[i]) == 0);
        SaveDataParam all{};
        CHECK(SaveDataGetParam_nid_postfix(&r.mount_point, 0, &all, sizeof(all), &got) == 0);
        CHECK(all.user_param == userParams[i] && all.mtime > 0);
        CHECK(SaveDataGetParam_nid_postfix(&r.mount_point, 1, title, 10, &got) == kParameter);   // buffer too small
        CHECK(SaveDataSetParam_nid_postfix(&r.mount_point, 9, title, 1) == kParameter);           // unknown type
        if (i == 0) {
            const unsigned char png[12] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};
            SaveDataIcon icon{const_cast<unsigned char*>(png), sizeof(png), sizeof(png), {}};
            CHECK(SaveDataSaveIcon_nid_postfix(&r.mount_point, &icon) == 0);
            unsigned char notPng[12] = {1};
            SaveDataIcon bad{notPng, sizeof(notPng), sizeof(notPng), {}};
            CHECK(SaveDataSaveIcon_nid_postfix(&r.mount_point, &bad) == kInvalidIcon);
            unsigned char back[32]{};
            SaveDataIcon out{back, sizeof(back), 0, {}};
            CHECK(SaveDataLoadIcon_nid_postfix(&r.mount_point, &out) == 0);
            CHECK(out.data_size == sizeof(png) && std::memcmp(back, png, sizeof(png)) == 0);
        }
        CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == 0);
    }
    SceSaveDataDirName found[4]{};
    SaveDataParam params[4]{};
    SaveDataSearchInfo infos[4]{};
    SaveDataDirNameSearchCond cond{};
    cond.user_id = 102;
    const auto pattern = Dir("SAVE%");
    cond.dir_name = &pattern;
    SaveDataDirNameSearchResult result{};
    result.dir_names = found;
    result.dir_names_num = 4;
    result.params = params;
    result.infos = infos;
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == 0);
    CHECK(result.hit_num == 2 && result.set_num == 2);
    CHECK(std::strcmp(found[0].data, "SAVE_A") == 0 && std::strcmp(found[1].data, "SAVE_B") == 0);
    CHECK(params[0].user_param == 9 && infos[0].blocks == 32768);
    cond.dir_name = nullptr;
    cond.key = 1;    // user param
    cond.order = 1;  // descending
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == 0);
    CHECK(result.hit_num == 3 && std::strcmp(found[0].data, "SAVE_A") == 0 && std::strcmp(found[2].data, "OTHER") == 0);
    result.dir_names_num = 1;
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == 0 && result.hit_num == 3 && result.set_num == 1);
    cond.key = 4;  // not a sort key
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == kParameter);
    // Another title's saves are searched in its own directory (none here).
    cond.key = 0;
    SceSaveDataTitleId other{};
    std::memcpy(other.data, "OTHR00000", 9);
    cond.title_id = &other;
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == 0 && result.hit_num == 0);
    // Delete: busy while mounted, removed (with its sidecars) otherwise.
    const auto victim = Dir("SAVE_B");
    SaveDataMountResult r{};
    CHECK(Mount(102, victim, RDWR, &r) == 0);
    SaveDataDelete del{};
    del.user_id = 102;
    del.dir_name = &victim;
    CHECK(SaveDataDelete_nid_postfix(&del) == kBusy);
    CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == 0);
    CHECK(SaveDataDelete_nid_postfix(&del) == 0);
    CHECK(!std::filesystem::exists(SaveRoot(102) / "SAVE_B"));
    CHECK(!std::filesystem::exists(SaveRoot(102) / "SAVE_B.param"));
    CHECK(!std::filesystem::exists(SaveRoot(102) / "SAVE_B.icon0.png"));
    CHECK(SaveDataDelete_nid_postfix(&del) == kNotFound);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

TEST(savedata_transactions) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    const int resource = SaveDataCreateTransactionResource_nid_postfix(0x10000);
    CHECK(resource > 0);
    const auto dir = Dir("TXN");
    SaveDataMount3 m{};
    m.user_id = 103;
    m.dir_name = &dir;
    m.mount_mode = RDWR | CREATE;
    m.resource = resource;
    SaveDataMountResult r{};
    CHECK(SaveDataMount3_nid_postfix(&m, &r) == 0);
    SaveDataPrepareParam prep{};
    prep.resource = resource;
    CHECK(SaveDataPrepare_nid_postfix(&r.mount_point, &prep) == 0);
    SaveDataCommitParam commit{};
    commit.resource = resource;
    CHECK(SaveDataCommit_nid_postfix(&commit) == 0);
    commit.resource = resource + 1000;
    CHECK(SaveDataCommit_nid_postfix(&commit) == kParameter);
    CHECK(SaveDataUmount2_nid_postfix(0, &r.mount_point) == 0);
    CHECK(SaveDataPrepare_nid_postfix(&r.mount_point, &prep) == kNotMounted);
    CHECK(SaveDataDeleteTransactionResource_nid_postfix(resource) == 0);
    CHECK(SaveDataDeleteTransactionResource_nid_postfix(resource) == kParameter);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

TEST(savedata_memory_roundtrip) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    SaveDataMemorySetup2 setup{};
    setup.user_id = 104;
    setup.slot_id = 0;
    setup.memory_size = 4096;
    SaveDataMemorySetupResult result{};
    CHECK(SaveDataSetupSaveDataMemory2_nid_postfix(&setup, &result) == 0 && result.existed_memory_size == 0);
    const char payload[] = "checkpoint-3";
    SaveDataMemoryData data{const_cast<char*>(payload), sizeof(payload), 100, {}};
    SaveDataMemorySet2 set{};
    set.user_id = 104;
    set.data = &data;
    set.data_num = 1;
    CHECK(SaveDataSetSaveDataMemory2_nid_postfix(&set) == 0);
    SaveDataMemoryData outOfRange{const_cast<char*>(payload), sizeof(payload), 4090, {}};
    set.data = &outOfRange;
    CHECK(SaveDataSetSaveDataMemory2_nid_postfix(&set) == kParameter);
    char back[sizeof(payload)]{};
    SaveDataMemoryData read{back, sizeof(back), 100, {}};
    SaveDataMemoryGet2 get{};
    get.user_id = 104;
    get.data = &read;
    CHECK(SaveDataGetSaveDataMemory2_nid_postfix(&get) == 0 && std::strcmp(back, payload) == 0);
    CHECK(SaveDataSetupSaveDataMemory2_nid_postfix(&setup, &result) == 0 && result.existed_memory_size == 4096);
    const std::int32_t sync[2] = {104, 0};
    CHECK(SaveDataSyncSaveDataMemory_nid_postfix(sync) == 0);
    const std::int32_t syncMissing[2] = {104, 7};
    CHECK(SaveDataSyncSaveDataMemory_nid_postfix(syncMissing) == kMemoryNotReady);
    get.slot_id = 7;
    CHECK(SaveDataGetSaveDataMemory2_nid_postfix(&get) == kMemoryNotReady);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

// REVIEW_MEDIA S1: SceSaveDataMemoryData is 64 bytes (40 reserved); entry i of a data array is read at that
// stride (AnyPS5's 24-byte struct read entry 1 from the middle of entry 0's reserved bytes).
TEST(savedata_memory_set_reads_every_entry_of_an_array) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    SaveDataMemorySetup2 setup{};
    setup.user_id = 105;
    setup.memory_size = 1024;
    SaveDataMemorySetupResult result{};
    CHECK(SaveDataSetupSaveDataMemory2_nid_postfix(&setup, &result) == 0);
    const char first[] = "alpha", second[] = "omega";
    SaveDataMemoryData entries[2]{};
    entries[0] = SaveDataMemoryData{const_cast<char*>(first), sizeof(first), 10, {}};
    entries[1] = SaveDataMemoryData{const_cast<char*>(second), sizeof(second), 700, {}};
    std::memset(entries[0].reserved, 0x5A, sizeof(entries[0].reserved));  // what the old stride took for entry 1
    SaveDataMemorySet2 set{};
    set.user_id = 105;
    set.data = entries;
    set.data_num = 2;
    CHECK(SaveDataSetSaveDataMemory2_nid_postfix(&set) == 0);
    char back[sizeof(second)]{};
    SaveDataMemoryData read{back, sizeof(back), 700, {}};
    SaveDataMemoryGet2 get{};
    get.user_id = 105;
    get.data = &read;
    CHECK(SaveDataGetSaveDataMemory2_nid_postfix(&get) == 0 && std::strcmp(back, second) == 0);
    read.offset = 10;
    CHECK(SaveDataGetSaveDataMemory2_nid_postfix(&get) == 0 && std::strcmp(back, first) == 0);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

TEST(savedata_memory_icon_validates_guest_buffer) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    SaveDataMemorySetup2 setup{};
    setup.user_id = 107;
    setup.slot_id = 0;
    setup.memory_size = 256;
    SaveDataMemorySetupResult result{};
    CHECK(SaveDataSetupSaveDataMemory2_nid_postfix(&setup, &result) == 0);

    const unsigned char png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    SaveDataMemorySet2 set{};
    set.user_id = 107;
    set.slot_id = 0;
    SaveDataIcon icon{const_cast<unsigned char*>(png), sizeof(png), sizeof(png), {}};
    set.icon = &icon;
    CHECK(SaveDataSetSaveDataMemory2_nid_postfix(&set) == 0);
    const auto iconPath = SaveRoot(107) / "_memory" / "slot0.png";
    CHECK(std::filesystem::is_regular_file(iconPath));
    CHECK(std::filesystem::file_size(iconPath) == sizeof(png));

    unsigned char shortBuffer[8]{};
    std::memcpy(shortBuffer, png, sizeof(png));
    icon.buf = shortBuffer;
    icon.buf_size = sizeof(shortBuffer) - 1;
    icon.data_size = sizeof(shortBuffer);
    const char shouldNotWrite[] = "bad-icon-update";
    SaveDataMemoryData pending{const_cast<char*>(shouldNotWrite), sizeof(shouldNotWrite), 5, {}};
    set.data = &pending;
    set.data_num = 1;
    CHECK(SaveDataSetSaveDataMemory2_nid_postfix(&set) == kInvalidIcon);
    char untouched[sizeof(shouldNotWrite)]{};
    const char expectedUntouched[sizeof(untouched)]{};
    SaveDataMemoryData read{untouched, sizeof(untouched), 5, {}};
    SaveDataMemoryGet2 get{};
    get.user_id = 107;
    get.slot_id = 0;
    get.data = &read;
    CHECK(SaveDataGetSaveDataMemory2_nid_postfix(&get) == 0 && std::memcmp(untouched, expectedUntouched, sizeof(untouched)) == 0);
    icon.buf = nullptr;
    icon.buf_size = sizeof(png);
    set.data = nullptr;
    set.data_num = 0;
    CHECK(SaveDataSetSaveDataMemory2_nid_postfix(&set) == kInvalidIcon);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

// REVIEW_MEDIA S2 + S4: the backup event carries the dir name at offset 32 (SceSaveDataTitleId is 16 bytes),
// and sceSaveDataBackup is published under its real NID z1JA8-iJt3k.
TEST(savedata_backup_event_layout_and_nid) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    const auto dir = Dir("SLOT9");
    SceSaveDataTitleId title{};
    std::memcpy(title.data, "TEST00000", 9);
    SaveDataBackup backup{};
    backup.user_id = 106;
    backup.title_id = &title;
    backup.dir_name = &dir;
    using BackupFn = int (*)(const SaveDataBackup*);
    CHECK(Fn<BackupFn>(g_saveDataBackupByNid)(&backup) == 0);
    unsigned char raw[sizeof(SaveDataEvent)];
    std::memset(raw, 0xEE, sizeof(raw));
    CHECK(SaveDataGetEventResult_nid_postfix(nullptr, reinterpret_cast<SaveDataEvent*>(raw)) == 0);
    std::uint32_t type = 0;
    std::int32_t user = 0;
    std::memcpy(&type, raw, 4);
    std::memcpy(&user, raw + 8, 4);
    CHECK(type == 2 && user == 106);
    CHECK(std::memcmp(raw + 16, "TEST00000", 10) == 0);    // title id (10 bytes incl. NUL)
    CHECK(std::strcmp(reinterpret_cast<const char*>(raw + 32), "SLOT9") == 0);  // dir name
    CHECK(SaveDataGetEventResult_nid_postfix(nullptr, reinterpret_cast<SaveDataEvent*>(raw)) == kNotFound);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

// REVIEW_MEDIA S3: a title id in a search / delete condition names a host directory; anything but letters and
// digits is refused, so "../" cannot reach (and delete) directories outside the savedata root.
TEST(savedata_title_id_cannot_leave_the_savedata_root) {
    CHECK(SaveDataInitialize3_nid_postfix(nullptr) == 0);
    const auto& gfs = prxtest::EnsureGuestFs();
    // <savedata>/107/../VICTIM == <savedata>/VICTIM: a directory a traversal could name.
    const auto victim = gfs.savedata / "VICTIM";
    std::filesystem::create_directories(victim);
    { std::ofstream(victim / "keep.txt") << "keep"; }
    SceSaveDataTitleId evil{};
    std::memcpy(evil.data, "..", 2);
    const auto dir = Dir("VICTIM");
    SaveDataDelete del{};
    del.user_id = 107;
    del.title_id = &evil;
    del.dir_name = &dir;
    CHECK(SaveDataDelete_nid_postfix(&del) == kParameter);
    CHECK(std::filesystem::exists(victim / "keep.txt"));
    SceSaveDataDirName found[4]{};
    SaveDataDirNameSearchCond cond{};
    cond.user_id = 107;
    cond.title_id = &evil;
    SaveDataDirNameSearchResult result{};
    result.dir_names = found;
    result.dir_names_num = 4;
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == kParameter);
    std::memcpy(evil.data, "AB/CD", 5);
    CHECK(SaveDataDirNameSearch_nid_postfix(&cond, &result) == kParameter);
    std::filesystem::remove_all(victim);
    CHECK(SaveDataTerminate_nid_postfix() == 0);
}

TEST(savedata_default_host_root) {
    const auto root = rt::savedata::DefaultHostRoot();
#if defined(__APPLE__)
    CHECK(root.string().find("/Library/Application Support/KytyNative/SaveData") != std::string::npos);
#else
    CHECK(root.filename() == "SaveData" && root.parent_path().filename() == "KytyNative");
#endif
}
