/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <queue>
#include <string>

#include <fmt/format.h>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/devices/stfs_container_device.h>
#include <rex/filesystem/devices/stfs_xbox.h>
#include <rex/string.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xcontent.h>
#include <rex/system/xam/content_device.h>
#include <rex/system/xam/content_manager.h>
#include <rex/system/xfile.h>
#include <rex/system/xobject.h>

namespace rex {
namespace system {
namespace xam {

static const char* kThumbnailFileName = "__thumbnail.png";

static const char* kGameUserContentDirName = "profile";

static const char* kGameContentHeaderDirName = "Headers";
// Packages being written again: the old ones until the new is closed
// (content_root/xuid/title_id/Replaced/content_type/file_name/).
static const char* kReplacedDirName = "Replaced";

static int content_device_id_ = 0;

ContentPackage::ContentPackage(KernelState* kernel_state, const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path)
    : kernel_state_(kernel_state), root_name_(root_name), package_path_(package_path), license_(0) {
  device_path_ = fmt::format("\\Device\\Content\\{0}\\", ++content_device_id_);
  content_data_ = data;

  auto fs = kernel_state_->file_system();
  auto device = std::make_unique<rex::filesystem::HostPathDevice>(device_path_, package_path, false,
                                                                  /*allow_share_delete=*/true);
  device->Initialize();
  fs->RegisterDevice(std::move(device));
  fs->RegisterSymbolicLink(root_name_ + ":", device_path_);
}

ContentPackage::~ContentPackage() {
  auto fs = kernel_state_->file_system();
  fs->UnregisterSymbolicLink(root_name_ + ":");
  fs->UnregisterDevice(device_path_);
}

namespace {
bool IsStfsHeader(const uint8_t* bytes) {
  return std::memcmp(bytes, "CON ", 4) == 0 || std::memcmp(bytes, "LIVE", 4) == 0 ||
         std::memcmp(bytes, "PIRS", 4) == 0;
}

bool SameNameIgnoringCase(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::tolower(static_cast<unsigned char>(x)) ==
                  std::tolower(static_cast<unsigned char>(y));
         });
}
}  // namespace

void ContentPackage::LoadPackageLicenseMask(const std::filesystem::path header_path) {
  if (!std::filesystem::exists(header_path)) {
    return;
  }

  auto file = rex::filesystem::OpenFile(header_path, "rb");
  if (!file) {
    return;
  }

  auto file_size = std::filesystem::file_size(header_path);
  if (file_size < sizeof(XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    fclose(file);
    return;
  }

  uint8_t magic[4] = {};
  if (fread(magic, 1, sizeof(magic), file) != sizeof(magic) || IsStfsHeader(magic)) {
    fclose(file);
    return;
  }
  fseek(file, sizeof(XCONTENT_AGGREGATE_DATA), SEEK_SET);
  fread(&license_, 1, sizeof(license_), file);
  fclose(file);
}

ContentManager::ContentManager(KernelState* kernel_state, const std::filesystem::path& root_path)
    : kernel_state_(kernel_state), root_path_(root_path) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ResolvePackageRoot(uint64_t xuid, XContentType content_type,
                                                         uint32_t title_id) {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }
  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str = fmt::format("{:08X}", uint32_t(content_type));

  // Package root path:
  // content_root/xuid/title_id/content_type/
  return root_path_ / xuid_str / title_id_str / content_type_str;
}

std::filesystem::path ContentManager::ResolvePackagePath(uint64_t xuid,
                                                         const XCONTENT_AGGREGATE_DATA& data) {
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;

  // DLCs are stored in common directory
  if (data.content_type == XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }

  // Content path:
  // content_root/xuid/title_id/content_type/data_file_name/
  auto package_root = ResolvePackageRoot(used_xuid, data.content_type, data.title_id);
  return package_root / rex::to_path(data.file_name());
}

std::filesystem::path ContentManager::ResolveReplacedPath(uint64_t xuid,
                                                          const XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  // (beside the content types, so the game's listings never see it)
  return package_path.parent_path().parent_path() / kReplacedDirName /
         package_path.parent_path().filename() / package_path.filename();
}

std::filesystem::path ContentManager::ResolvePackageHeaderPath(const std::string_view file_name,
                                                               uint64_t xuid, uint32_t title_id,
                                                               XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  if (content_type == XContentType::kMarketplaceContent) {
    xuid = 0;
  }

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str = fmt::format("{:08X}", uint32_t(content_type));
  std::string final_name = std::string(file_name) + ".header";

  // Header root path:
  // content_root/xuid/title_id/Headers/content_type/filename.header
  return root_path_ / xuid_str / title_id_str / kGameContentHeaderDirName / content_type_str /
         final_name;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(uint32_t device_id, uint64_t xuid,
                                                                 XContentType content_type,
                                                                 uint32_t title_id) {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  RestoreReplaced(xuid, content_type, title_id);

  // Search path:
  // content_root/xuid/title_id/type_name/*
  auto package_root = ResolvePackageRoot(xuid, content_type, title_id);
  auto file_infos = rex::filesystem::ListFiles(package_root);
  for (const auto& file_info : file_infos) {
    if (file_info.type != rex::filesystem::FileInfo::Type::kDirectory) {
      // Directories only.
      continue;
    }

    // ReadContentHeaderFile's failures are Win32 codes (X_ERROR_FILE_NOT_FOUND
    // is 2), which XSUCCEEDED counts as success: compare with success itself,
    // or a folder without a usable header is listed as an empty record.
    XCONTENT_AGGREGATE_DATA content_data{};
    if (ReadContentHeaderFile(rex::path_to_utf8(file_info.name), xuid, title_id, content_type,
                              content_data) == X_ERROR_SUCCESS) {
      result.emplace_back(std::move(content_data));
    } else {
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      if (content_data.display_name().empty()) {  // (an STFS header's name stays)
        content_data.set_display_name(rex::path_to_utf16(file_info.name));
      }
      content_data.set_file_name(rex::path_to_utf8(file_info.name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(std::move(content_data));
    }
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  if (!std::filesystem::exists(package_path)) {
    return nullptr;
  }
  auto package = std::make_unique<ContentPackage>(kernel_state_, root_name, data, package_path);
  return package;
}

bool ContentManager::ContentExists(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  RestoreReplaced(xuid, data);
  auto path = ResolvePackagePath(xuid, data);
  return std::filesystem::exists(path);
}

X_RESULT ContentManager::WriteContentHeaderFile(uint64_t xuid, XCONTENT_AGGREGATE_DATA data,
                                                uint32_t license_mask) {
  if (data.title_id == uint32_t(-1)) {
    data.title_id = kernel_state_->title_id();
  }
  if (data.xuid == uint64_t(-1)) {
    data.xuid = xuid;
  }
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;

  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  auto parent_path = header_path.parent_path();

  if (!std::filesystem::exists(parent_path)) {
    if (!std::filesystem::create_directories(parent_path)) {
      return X_ERROR_ACCESS_DENIED;
    }
  }

  rex::filesystem::CreateEmptyFile(header_path);

  auto file = rex::filesystem::OpenFile(header_path, "wb");
  if (!file) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  fwrite(&data, 1, sizeof(XCONTENT_AGGREGATE_DATA), file);
  if (license_mask != 0) {
    fwrite(&license_mask, 1, sizeof(license_mask), file);
  }
  fclose(file);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::ReadContentHeaderFile(const std::string_view file_name, uint64_t xuid,
                                               uint32_t title_id, XContentType content_type,
                                               XCONTENT_AGGREGATE_DATA& data) const {
  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);
  constexpr uint32_t header_size = sizeof(XCONTENT_AGGREGATE_DATA);

  if (!std::filesystem::exists(header_file_path)) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  auto file = rex::filesystem::OpenFile(header_file_path, "rb");
  if (!file) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  auto file_size = std::filesystem::file_size(header_file_path);
  if (file_size < header_size) {
    fclose(file);
    return X_ERROR_FILE_NOT_FOUND;
  }

  // (an STFS header's metadata too, when the file holds it)
  std::array<uint8_t, sizeof(rex::filesystem::StfsHeader)> buffer{};
  size_t result = fread(buffer.data(), 1, buffer.size(), file);
  fclose(file);

  if (result < header_size) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  // A header from a console or another emulator (an STFS package header,
  // "CON "/"LIVE"/"PIRS", 40 KB) isn't this layout: read as one, it names a
  // package that doesn't exist, and the title makes a new one over the
  // player's. Report it missing, so the caller describes the save from its
  // folder, but with the display name it holds: titles show it (a save's
  // slot text: chapter, time, score).
  if (IsStfsHeader(buffer.data())) {
    if (result >= sizeof(rex::filesystem::StfsHeader)) {
      const auto* stfs = reinterpret_cast<const rex::filesystem::StfsHeader*>(buffer.data());
      std::u16string name = stfs->metadata.display_name(XLanguage::kEnglish);
      for (uint32_t lang = 1; name.empty() && lang <= 12; ++lang) {
        name = stfs->metadata.display_name(XLanguage(lang));
      }
      if (!name.empty()) {
        data.set_display_name(name);
      }
    }
    return X_ERROR_FILE_NOT_FOUND;
  }
  std::memcpy(&data, buffer.data(), header_size);
  if (!SameNameIgnoringCase(data.file_name(), file_name)) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  // The folder's spelling: paths are case-sensitive on Linux.
  data.set_file_name(file_name);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CreateContent(const std::string_view root_name, uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  if (std::filesystem::exists(package_path)) {
    return X_ERROR_ALREADY_EXISTS;
  }
  if (!std::filesystem::create_directories(package_path)) {
    return X_ERROR_ACCESS_DENIED;
  }
  auto package = ResolvePackage(root_name, xuid, data);
  assert_not_null(package);

  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
    open_packages_.insert({string::string_key_case::create(root_name), package.release()});
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContent(const std::string_view root_name, uint64_t xuid,
                                     const XCONTENT_AGGREGATE_DATA& data,
                                     uint32_t& content_license) {
  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  if (!std::filesystem::exists(package_path)) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  auto package = ResolvePackage(root_name, xuid, data);
  assert_not_null(package);
  package->LoadPackageLicenseMask(ResolvePackageHeaderPath(
      data.file_name(), xuid, kernel_state_->title_id(), data.content_type));
  content_license = package->GetPackageLicense();

  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
    open_packages_.insert({string::string_key_case::create(root_name), package.release()});
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CloseContent(const std::string_view root_name) {
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    // Some games use different casing between Create and Close (e.g. "save" vs "SAVE")
    auto it = open_packages_.find(string::string_key_case(root_name));
    if (it == open_packages_.end()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = DetachPackage(it);
  }
  delete package;
  CommitReplaced(root_name);
  return X_ERROR_SUCCESS;
}

// A package written again (ReplaceContent) keeps its old copy in
// Replaced/<type>/<name>/, its old header as <name>.header beside it. Closed,
// <name>.done is made first, then the old copy removed: a copy with .done is
// garbage, one without it is put back (the new package was never finished).
static std::filesystem::path WithSuffix(const std::filesystem::path& path, const char* suffix) {
  auto result = path;
  result += suffix;
  return result;
}

static void RemoveReplacedCopy(const std::filesystem::path& replaced_path) {
  std::error_code ec;
  std::filesystem::remove_all(replaced_path, ec);
  if (ec) {
    REXLOG_WARN("content: the old copy of {} couldn't be removed ({}): kept, marked done",
                rex::path_to_utf8(replaced_path.filename()), ec.message());
    return;  // (.done stays: removed at the next start)
  }
  std::filesystem::remove(WithSuffix(replaced_path, ".header"), ec);
  std::filesystem::remove(WithSuffix(replaced_path, ".done"), ec);
  // (the Replaced folders too, when nothing else waits in them)
  std::filesystem::remove(replaced_path.parent_path(), ec);
  std::filesystem::remove(replaced_path.parent_path().parent_path(), ec);
}

void ContentManager::CommitReplaced(const std::string_view root_name) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = replaced_packages_.find(string::string_key_case(root_name));
  if (it == replaced_packages_.end()) {
    return;
  }
  const auto replaced_path = it->second;
  replaced_packages_.erase(it);
  // The new package is complete: marked so before anything of the old one
  // goes, so a removal cut short is never taken for an unfinished write.
  auto done = rex::filesystem::OpenFile(WithSuffix(replaced_path, ".done"), "wb");
  if (done) {
    fclose(done);
    RemoveReplacedCopy(replaced_path);
  } else {
    // (no mark: moved to a .discard name first, which a restore removes while
    // the package is there, so a removal cut short is never put back)
    std::error_code ec;
    auto discard_path = WithSuffix(replaced_path, ".discard");
    std::filesystem::remove_all(discard_path, ec);
    std::filesystem::rename(replaced_path, discard_path, ec);
    if (ec) {
      REXLOG_WARN("content: {} couldn't be marked written nor moved ({}): the old copy kept",
                  rex::path_to_utf8(replaced_path.filename()), ec.message());
      // (still pending here, so not put back over the new one while running)
      replaced_packages_[string::string_key_case::create(root_name)] = replaced_path;
      return;
    }
    std::filesystem::remove_all(discard_path, ec);
    std::filesystem::remove(WithSuffix(replaced_path, ".header"), ec);
  }
  REXLOG_INFO("content: {} written, the old copy removed", rex::path_to_utf8(replaced_path.filename()));
}

void ContentManager::AdoptReplaced(const std::string_view root_name, uint64_t xuid,
                                   const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();
  auto replaced_path = ResolveReplacedPath(xuid, data);
  std::error_code ec;
  if (std::filesystem::exists(replaced_path, ec)) {
    // (written over in place while an old copy waits: that copy is now the
    // one before this write, removed when it's closed, as ReplaceContent's)
    replaced_packages_[string::string_key_case::create(root_name)] = replaced_path;
  }
}

void ContentManager::DropReplaced(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();
  auto replaced_path = ResolveReplacedPath(xuid, data);
  for (auto it = replaced_packages_.begin(); it != replaced_packages_.end();) {
    it = it->second == replaced_path ? replaced_packages_.erase(it) : std::next(it);
  }
  std::error_code ec;
  if (std::filesystem::exists(replaced_path, ec)) {
    RemoveReplacedCopy(replaced_path);
  }
}

X_RESULT ContentManager::ReplaceContent(const std::string_view root_name, uint64_t xuid,
                                        const XCONTENT_AGGREGATE_DATA& data) {
  // (all of it under the lock: a listing or create on another thread must
  // never see the old copy moved aside and not yet known as being written)
  auto global_lock = global_critical_region_.Acquire();
  if (IsContentOpen(data)) {
    return X_ERROR_ACCESS_DENIED;
  }
  if (open_packages_.count(string::string_key_case(root_name))) {
    return X_ERROR_ALREADY_EXISTS;  // (CreateContent would refuse it too)
  }
  auto package_path = ResolvePackagePath(xuid, data);
  auto replaced_path = ResolveReplacedPath(xuid, data);
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  std::error_code ec;
  if (std::filesystem::exists(replaced_path, ec)) {
    // (one RestoreReplaced couldn't put back: kept, the package written over
    // in place by the caller instead of deleted)
    return X_ERROR_ALREADY_EXISTS;
  }
  std::filesystem::create_directories(replaced_path.parent_path(), ec);
  // (a mark left from an earlier removal would make this copy garbage)
  std::filesystem::remove(WithSuffix(replaced_path, ".done"), ec);
  if (ec || std::filesystem::exists(WithSuffix(replaced_path, ".done"), ec)) {
    return X_ERROR_ACCESS_DENIED;
  }
  std::filesystem::remove(WithSuffix(replaced_path, ".header"), ec);
  if (std::filesystem::exists(header_path, ec)) {
    std::filesystem::copy_file(header_path, WithSuffix(replaced_path, ".header"), ec);
  }
  // (a rename: the old files stay whole, and nothing of them is lost if the
  // game stops before the new package is written)
  std::filesystem::rename(package_path, replaced_path, ec);
  if (ec) {
    REXLOG_WARN("content: {} couldn't be moved aside to write it again ({})",
                rex::path_to_utf8(package_path.filename()), ec.message());
    std::filesystem::remove(WithSuffix(replaced_path, ".header"), ec);
    return X_ERROR_ACCESS_DENIED;
  }
  X_RESULT result = CreateContent(root_name, xuid, data);
  if (result != X_ERROR_SUCCESS) {
    std::error_code ec2;
    std::filesystem::remove_all(package_path, ec2);
    std::filesystem::rename(replaced_path, package_path, ec2);
    std::filesystem::remove(WithSuffix(replaced_path, ".header"), ec2);
    return result;
  }
  replaced_packages_[string::string_key_case::create(root_name)] = replaced_path;
  REXLOG_INFO("content: {} written again, the old copy kept until it's closed",
              rex::path_to_utf8(package_path.filename()));
  return X_ERROR_SUCCESS;
}

void ContentManager::RestoreReplaced(uint64_t xuid, XContentType content_type, uint32_t title_id) {
  RestoreReplacedIn(ResolvePackageRoot(xuid, content_type, title_id));
}

void ContentManager::RestoreReplaced(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  RestoreReplacedIn(ResolvePackagePath(xuid, data).parent_path());
}

void ContentManager::RestoreReplacedIn(const std::filesystem::path& package_root) {
  auto replaced_root = package_root.parent_path() / kReplacedDirName / package_root.filename();
  std::error_code ec;
  if (!std::filesystem::is_directory(replaced_root, ec)) {
    return;
  }
  auto global_lock = global_critical_region_.Acquire();
  std::vector<std::filesystem::path> copies;
  std::vector<std::filesystem::path> header_copies;
  std::filesystem::directory_iterator iter(replaced_root, ec), iter_end;
  for (; !ec && iter != iter_end; iter.increment(ec)) {
    const auto& entry = *iter;
    std::error_code ec2;
    if (!entry.is_directory(ec2)) {
      if (entry.path().extension() == ".header") {
        header_copies.push_back(entry.path());
      }
      continue;  // (.done files: beside their copies)
    }
    if (entry.path().extension() != ".discard") {
      copies.push_back(entry.path());
    } else {
      // (a restore cut short between its two renames)
      auto package_path = package_root / entry.path().stem();
      if (!std::filesystem::exists(package_path, ec2) &&
          !std::filesystem::exists(replaced_root / entry.path().stem(), ec2)) {
        std::filesystem::rename(entry.path(), package_path, ec2);
      } else {
        std::filesystem::remove_all(entry.path(), ec2);
      }
    }
  }
  // (a header copy without its package copy: a restore stopped after its
  // renames, before the header went back)
  for (const auto& header_copy : header_copies) {
    std::error_code ec2;
    auto name = header_copy.stem();
    if (std::filesystem::exists(replaced_root / name, ec2)) {
      continue;
    }
    if (!std::filesystem::exists(WithSuffix(replaced_root / name, ".done"), ec2)) {
      auto header_path = package_root.parent_path() / kGameContentHeaderDirName /
                         package_root.filename() / header_copy.filename();
      if (!std::filesystem::copy_file(header_copy, header_path,
                                      std::filesystem::copy_options::overwrite_existing, ec2)) {
        continue;
      }
    }
    std::filesystem::remove(header_copy, ec2);
  }
  for (const auto& old_path : copies) {
    bool pending = false;
    for (const auto& [root, path] : replaced_packages_) {
      pending |= path == old_path;
    }
    if (pending) {
      continue;  // (being written now)
    }
    std::error_code ec2;
    if (std::filesystem::exists(WithSuffix(old_path, ".done"), ec2)) {
      RemoveReplacedCopy(old_path);  // (the new one was finished)
      continue;
    }
    // (never one mounted now)
    auto open_path = package_root / old_path.filename();
    bool mounted = false;
    for (const auto& [root, package] : open_packages_) {
      mounted |= package->package_path() == open_path;
    }
    if (mounted) {
      continue;
    }
    // Put back with renames only: the unfinished package aside, the old in
    // its place, and the unfinished one removed last.
    auto package_path = package_root / old_path.filename();
    auto discard_path = WithSuffix(old_path, ".discard");
    std::filesystem::remove_all(discard_path, ec2);
    bool had_package = std::filesystem::exists(package_path, ec2);
    if (had_package) {
      std::filesystem::rename(package_path, discard_path, ec2);
      if (ec2) {
        REXLOG_WARN("content: {} was left unfinished and couldn't be put back ({})",
                    rex::path_to_utf8(package_path.filename()), ec2.message());
        continue;
      }
    }
    std::filesystem::rename(old_path, package_path, ec2);
    if (ec2) {
      std::error_code ec3;
      if (had_package) {
        std::filesystem::rename(discard_path, package_path, ec3);
      }
      REXLOG_WARN("content: {} was left unfinished and couldn't be put back ({})",
                  rex::path_to_utf8(package_path.filename()), ec2.message());
      continue;
    }
    auto header_copy = WithSuffix(old_path, ".header");
    if (std::filesystem::exists(header_copy, ec2)) {
      auto header_path = package_root.parent_path() / kGameContentHeaderDirName /
                         package_root.filename() / WithSuffix(old_path.filename(), ".header");
      if (std::filesystem::copy_file(header_copy, header_path,
                                     std::filesystem::copy_options::overwrite_existing, ec2)) {
        std::filesystem::remove(header_copy, ec2);
      }
    }
    std::filesystem::remove_all(discard_path, ec2);
    std::filesystem::remove(replaced_root, ec2);
    std::filesystem::remove(replaced_root.parent_path(), ec2);
    REXLOG_WARN("content: {} was being written when the game stopped: the copy before it put back",
                rex::path_to_utf8(package_path.filename()));
  }
}

X_RESULT ContentManager::GetContentThumbnail(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
                                             std::vector<uint8_t>* buffer) {
  auto global_lock = global_critical_region_.Acquire();
  auto package_path = ResolvePackagePath(xuid, data);
  auto thumb_path = package_path / kThumbnailFileName;
  if (std::filesystem::exists(thumb_path)) {
    auto file = rex::filesystem::OpenFile(thumb_path, "rb");
    fseek(file, 0, SEEK_END);
    size_t file_len = ftell(file);
    fseek(file, 0, SEEK_SET);
    buffer->resize(file_len);
    fread(const_cast<uint8_t*>(buffer->data()), 1, buffer->size(), file);
    fclose(file);
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_FILE_NOT_FOUND;
  }
}

X_RESULT ContentManager::SetContentThumbnail(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
                                             std::vector<uint8_t> buffer) {
  auto global_lock = global_critical_region_.Acquire();
  auto package_path = ResolvePackagePath(xuid, data);
  std::filesystem::create_directories(package_path);
  if (std::filesystem::exists(package_path)) {
    auto thumb_path = package_path / kThumbnailFileName;
    auto file = rex::filesystem::OpenFile(thumb_path, "wb");
    fwrite(buffer.data(), 1, buffer.size(), file);
    fclose(file);
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_FILE_NOT_FOUND;
  }
}

X_RESULT ContentManager::DeleteContent(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsContentOpen(data)) {
    // TODO(Gliniak): Get real error code for this case.
    return X_ERROR_ACCESS_DENIED;
  }

  DropReplaced(xuid, data);
  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  auto dir_removed = std::filesystem::remove_all(package_path, ec);
  if (ec ||
      std::filesystem::status(package_path, ec).type() != std::filesystem::file_type::not_found) {
    return X_ERROR_ACCESS_DENIED;
  }

  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  std::error_code ec2;
  bool header_removed = std::filesystem::remove(header_path, ec2);

  if (dir_removed > 0 || header_removed) {
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

X_RESULT ContentManager::UnmountContent(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  ContentPackage* package = nullptr;
  std::string root_name;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = FindOpenPackageByData(data);
    if (it == open_packages_.end()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    root_name = std::string(it->first.view());
    package = DetachPackage(it);
  }
  delete package;
  CommitReplaced(root_name);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::UnmountAndDeleteContent(uint64_t xuid,
                                                 const XCONTENT_AGGREGATE_DATA& data) {
  // Unmount phase: tolerant of not-mounted state
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = FindOpenPackageByData(data);
    if (it != open_packages_.end()) {
      package = DetachPackage(it);
    }
  }
  delete package;
  DropReplaced(xuid, data);

  // Delete phase: remove package directory and .header file
  auto package_path = ResolvePackagePath(xuid, data);

  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);

  std::error_code ec;
  auto dir_removed = std::filesystem::remove_all(package_path, ec);
  if (ec ||
      std::filesystem::status(package_path, ec).type() != std::filesystem::file_type::not_found) {
    return X_ERROR_ACCESS_DENIED;
  }

  std::error_code ec2;
  bool header_removed = std::filesystem::remove(header_path, ec2);

  if (dir_removed > 0 || header_removed) {
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

std::filesystem::path ContentManager::ResolveGameUserContentPath() {
  auto title_id = fmt::format("{:08X}", kernel_state_->title_id());
  auto user_name = rex::to_path(kernel_state_->user_profile()->name());

  // Per-game per-profile data location:
  // content_root/title_id/profile/user_name
  return root_path_ / title_id / kGameUserContentDirName / user_name;
}

std::unordered_map<string::string_key_case, ContentPackage*,
                   string::string_key_case::Hash>::iterator
ContentManager::FindOpenPackageByData(const XCONTENT_AGGREGATE_DATA& data) {
  // Resolve kCurrentlyRunningTitleId so both sides compare actual title IDs.
  uint32_t query_title = data.title_id;
  if (query_title == kCurrentlyRunningTitleId) {
    query_title = kernel_state_->title_id();
  }

  for (auto it = open_packages_.begin(); it != open_packages_.end(); ++it) {
    const auto& pkg = it->second->GetPackageContentData();

    uint32_t pkg_title = pkg.title_id;
    if (pkg_title == kCurrentlyRunningTitleId) {
      pkg_title = kernel_state_->title_id();
    }

    // Match on content_type + file_name + resolved title_id.
    // device_id is a virtual storage selector, not a content identifier.
    if (data.content_type == pkg.content_type && data.file_name() == pkg.file_name() &&
        query_title == pkg_title) {
      return it;
    }
  }
  return open_packages_.end();
}

ContentPackage* ContentManager::DetachPackage(
    std::unordered_map<string::string_key_case, ContentPackage*,
                       string::string_key_case::Hash>::iterator it) {
  CloseOpenedFilesFromContent(it->first.view());
  ContentPackage* package = it->second;
  open_packages_.erase(it);
  return package;
}

bool ContentManager::IsContentOpen(const XCONTENT_AGGREGATE_DATA& data) const {
  return std::any_of(open_packages_.cbegin(), open_packages_.cend(), [&data](const auto& content) {
    return data == content.second->GetPackageContentData();
  });
}

std::filesystem::path ContentManager::GetOpenPackagePath(const std::string_view root_name) const {
  auto it = open_packages_.find(string::string_key_case(root_name));
  if (it == open_packages_.end()) {
    return {};
  }
  return it->second->package_path();
}

void ContentManager::CloseOpenedFilesFromContent(const std::string_view root_name) {
  // TODO(Gliniak): Cleanup this code to care only about handles
  // related to provided content
  const std::vector<object_ref<XFile>> all_files_handles =
      kernel_state_->object_table()->GetObjectsByType<XFile>(XObject::Type::File);

  std::string resolved_path = "";
  kernel_state_->file_system()->FindSymbolicLink(std::string(root_name) + ':', resolved_path);

  for (const object_ref<XFile>& file : all_files_handles) {
    std::string file_path = file->entry()->absolute_path();
    bool is_file_inside_content = rex::string::utf8_starts_with(file_path, resolved_path);

    if (is_file_inside_content) {
      file->ReleaseHandle();
    }
  }
}

static X_RESULT ExtractEntry(rex::filesystem::Entry* entry,
                             const std::filesystem::path& base_path) {
  auto dest_path = base_path / rex::to_path(rex::string::utf8_fix_path_separators(entry->path()));

  if (entry->attributes() & rex::filesystem::kFileAttributeDirectory) {
    std::error_code ec;
    std::filesystem::create_directories(dest_path, ec);
    if (ec) {
      return X_ERROR_ACCESS_DENIED;
    }
    return X_ERROR_SUCCESS;
  }

  // Ensure parent directory exists
  std::error_code ec;
  std::filesystem::create_directories(dest_path.parent_path(), ec);

  rex::filesystem::File* in_file = nullptr;
  X_STATUS status = entry->Open(rex::filesystem::FileAccess::kFileReadData, &in_file);
  if (status != X_STATUS_SUCCESS) {
    return X_ERROR_ACCESS_DENIED;
  }

  auto out_file = rex::filesystem::OpenFile(dest_path, "wb");
  if (!out_file) {
    in_file->Destroy();
    return X_ERROR_ACCESS_DENIED;
  }

  constexpr size_t kBufferSize = 4 * 1024 * 1024;  // 4 MiB
  auto buffer = std::make_unique<uint8_t[]>(kBufferSize);
  size_t remaining = entry->size();
  size_t offset = 0;

  while (remaining > 0) {
    size_t bytes_read = 0;
    size_t to_read = std::min(remaining, kBufferSize);
    in_file->ReadSync(std::span<uint8_t>(buffer.get(), to_read), offset, &bytes_read);
    if (bytes_read == 0 || fwrite(buffer.get(), 1, bytes_read, out_file) != bytes_read) {
      break;
    }
    offset += bytes_read;
    remaining -= bytes_read;
  }

  // A short read (truncated package) or a failed write (full disk) is an
  // error, not a smaller file.
  bool closed = fclose(out_file) == 0;
  in_file->Destroy();
  return remaining == 0 && closed ? X_ERROR_SUCCESS : X_ERROR_ACCESS_DENIED;
}

X_RESULT ContentManager::InstallContent(const std::filesystem::path& package_path) {
  if (!std::filesystem::exists(package_path)) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  // Mount the STFS package as a virtual filesystem device
  auto device = std::make_unique<rex::filesystem::StfsContainerDevice>("", package_path);
  if (!device->Initialize()) {
    return X_ERROR_ACCESS_DENIED;
  }

  // Derive install destination:
  // root_path_/0000000000000000/{title_id}/00000002/{filename}/
  auto file_name = rex::path_to_utf8(package_path.filename());

  XCONTENT_AGGREGATE_DATA content_data;
  content_data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
  content_data.content_type = XContentType::kMarketplaceContent;
  content_data.title_id = kernel_state_->title_id();
  content_data.xuid = 0;
  content_data.set_file_name(file_name);

  // Read display name from STFS metadata
  auto display_name = device->header().metadata.display_name(rex::system::XLanguage::kEnglish);
  if (!display_name.empty()) {
    content_data.set_display_name(display_name);
  } else {
    content_data.set_display_name(rex::path_to_utf16(package_path.filename()));
  }

  auto install_path = ResolvePackagePath(0, content_data);

  // A reinstall starts clean (no old files or header mixed with the new),
  // and a failed install leaves nothing the game would list.
  std::error_code ec;
  auto header_path = ResolvePackageHeaderPath(file_name, 0, uint32_t(content_data.title_id),
                                              XContentType::kMarketplaceContent);
  std::filesystem::remove(header_path, ec);
  std::filesystem::remove_all(install_path, ec);
  auto fail = [&](X_RESULT result) {
    std::error_code ignored;
    std::filesystem::remove_all(install_path, ignored);
    return result;
  };

  // Create destination directory
  std::filesystem::create_directories(install_path, ec);
  if (ec) {
    return fail(X_ERROR_ACCESS_DENIED);
  }

  // Extract all files breadth-first
  auto* root = device->ResolvePath("");
  if (!root) {
    return fail(X_ERROR_ACCESS_DENIED);
  }

  std::queue<rex::filesystem::Entry*> queue;
  queue.push(root);

  while (!queue.empty()) {
    auto* entry = queue.front();
    queue.pop();

    for (auto& child : entry->children()) {
      queue.push(child.get());
    }

    auto result = ExtractEntry(entry, install_path);
    if (result != X_ERROR_SUCCESS) {
      return fail(result);
    }
  }

  // Compute license mask from STFS header licenses
  uint32_t license_mask = 0;
  for (size_t i = 0; i < 0x10; i++) {
    if (device->header().header.licenses[i].license_flags) {
      license_mask |= device->header().header.licenses[i].license_bits;
    }
  }

  // Write .header file
  auto result = WriteContentHeaderFile(0, content_data, license_mask);
  return result == X_ERROR_SUCCESS ? result : fail(result);
}

}  // namespace xam
}  // namespace system
}  // namespace rex
