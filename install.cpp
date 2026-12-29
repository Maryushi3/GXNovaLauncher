// The launcher's first run (install.h).

#include "install.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <memory>
#include <string_view>
#include <vector>

#include "game.h"
#include "zip.h"

namespace launcher {
namespace {

// Whether `folder` is inside the repository the build was made from (the parent of its assets\ folder): a
// development build run from out\build\. A copy anywhere else (a release package, an installation) is not, even
// on the machine that built it.
bool InsideRepository(const std::filesystem::path& folder, const std::filesystem::path& repository_assets) {
  std::error_code ec;
  auto normal = [&ec](const std::filesystem::path& p) {
    std::wstring s = std::filesystem::weakly_canonical(p, ec).generic_wstring();
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
    if (!s.empty() && s.back() != L'/') s += L'/';
    return s;
  };
  std::wstring root = normal(repository_assets.parent_path());
  std::wstring inside = normal(folder);
  return root.size() > 1 && inside.compare(0, root.size(), root) == 0;
}

std::string Utf8(const std::wstring& text) {
  if (text.empty()) return {};
  int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0, nullptr, nullptr);
  std::string out(size_t(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), out.data(), length, nullptr, nullptr);
  return out;
}

std::string SystemMessage(unsigned long code) {
  wchar_t* buffer = nullptr;
  DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                nullptr, DWORD(code), 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
  std::wstring text = length ? std::wstring(buffer, length) : L"Error " + std::to_wstring(code);
  LocalFree(buffer);
  while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r' || text.back() == L'.')) text.pop_back();
  return Utf8(text);
}

std::filesystem::path FromUtf8(const std::string& path) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));
}

struct Handle {
  HANDLE h = INVALID_HANDLE_VALUE;
  ~Handle() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
};

// A zip's names are written under the game's folder only.
bool SafeName(const std::string& name) {
  if (name.empty() || name.front() == '/' || name.find(':') != std::string::npos) return false;
  for (const auto& part : FromUtf8(name)) {
    if (part == L"..") return false;
  }
  return true;
}

bool IsExecutable(const std::string& name) { return _stricmp(name.c_str(), game::kDiscExecutable) == 0; }

}  // namespace

std::filesystem::path GameFilesFolder(const std::filesystem::path& exe_dir) {
  std::error_code ec;
  if (std::filesystem::exists(exe_dir / "assets" / game::kDiscExecutable, ec)) return exe_dir / "assets";
#ifdef LAUNCHER_DEFAULT_GAME_ROOT
  // A development build run from the repository: the game falls back to the repository's assets\ (src/startup.cpp,
  // DefaultGameRoot). A package or an installation asks for the ISO, even on the machine that built it.
  std::filesystem::path repository(LAUNCHER_DEFAULT_GAME_ROOT);
  if (InsideRepository(exe_dir, repository) && std::filesystem::exists(repository / game::kDiscExecutable, ec)) {
    return repository;
  }
#endif
  return {};
}

std::filesystem::path GameDataRoot(const std::filesystem::path& exe_dir) {
  // The SDK's forms: --game_data_root=<folder> and --game_data_root <folder>.
  int count = 0;
  LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
  std::filesystem::path root;
  for (int i = 1; arguments && i < count; ++i) {
    std::wstring_view argument(arguments[i]);
    constexpr std::wstring_view kName = L"--game_data_root";
    if (argument.rfind(kName, 0) != 0) continue;
    if (argument.size() > kName.size() && argument[kName.size()] == L'=') {
      root = std::wstring(argument.substr(kName.size() + 1));
    } else if (argument.size() == kName.size() && i + 1 < count) {
      root = arguments[i + 1];
    }
  }
  LocalFree(arguments);
  if (root.empty()) return GameFilesFolder(exe_dir);
  return root.is_absolute() ? root : exe_dir / root;
}

bool GameInstalled(const std::filesystem::path& exe_dir) {
  return !GameFilesFolder(exe_dir).empty() ||
         std::wstring(GetCommandLineW()).find(L"--game_data_root") != std::wstring::npos;
}

IsoCheck CheckIso(const std::filesystem::path& path) {
  IsoCheck check;
  check.path = path;
  std::error_code ec;
  check.file_size = std::filesystem::file_size(path, ec);
  switch (iso::Read(path, check.image)) {
    case iso::Status::kOk:
      break;
    case iso::Status::kNotXdvdfs:
      check.result = IsoCheck::Result::kNotXbox;
      return check;
    default:
      check.result = IsoCheck::Result::kUnreadable;
      return check;
  }
  auto xex = std::find_if(check.image.files.begin(), check.image.files.end(), [](const iso::File& f) {
    return _stricmp(f.path.c_str(), game::kDiscExecutable) == 0;
  });
  if (xex == check.image.files.end()) {
    check.result = IsoCheck::Result::kNoExecutable;
    return check;
  }
  std::vector<uint8_t> data;
  if (!iso::ReadFile(path, *xex, data)) {
    check.result = IsoCheck::Result::kUnreadable;
    return check;
  }
  check.title_id = iso::XexTitleId(data);
  check.crc = iso::Crc32(data.data(), data.size());
  check.result = check.title_id != game::kTitleId        ? IsoCheck::Result::kOtherGame
                 : check.crc != game::kExecutableCrc32 ? IsoCheck::Result::kOtherVersion
                                                       : IsoCheck::Result::kValid;
  return check;
}

bool HasAddOn() { return game::kAddOn.name[0] != '\0'; }

bool OnlyAddOnMissing(const std::filesystem::path& exe_dir) {
  if (!HasAddOn()) return false;
  std::ifstream file(exe_dir / "assets" / game::kDiscExecutable, std::ios::binary);
  if (!file) return false;
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  return iso::Crc32(data.data(), data.size()) == game::kExecutableCrc32;
}

AddOnCheck CheckAddOn(const std::filesystem::path& path) {
  AddOnCheck check;
  check.path = path;
  std::error_code ec;
  check.file_size = std::filesystem::file_size(path, ec);
  zip::Archive archive;
  std::string error;
  if (ec || !archive.Open(path, &error)) return check;
  bool executable = false;
  for (const zip::Entry& entry : archive.entries()) {
    if (!SafeName(entry.name)) return check;
    executable |= IsExecutable(entry.name) && entry.crc == game::kAddOn.executable_crc32;
  }
  check.valid = executable;
  return check;
}

uint64_t FreeSpace(const std::filesystem::path& path) {
  ULARGE_INTEGER available;
  return GetDiskFreeSpaceExW(path.c_str(), &available, nullptr, nullptr) ? available.QuadPart : 0;
}

Extraction::~Extraction() { Cancel(); }

void Extraction::Start(const std::filesystem::path& iso_path, const iso::Image& image,
                       const std::filesystem::path& destination, const std::filesystem::path& add_on) {
  Cancel();
  cancel_ = false;
  {
    std::lock_guard lock(mutex_);
    progress_ = {};
    progress_.state = State::kRunning;
    progress_.total = image.total_bytes + (add_on.empty() ? 0 : game::kAddOn.bytes);
  }
  worker_ = std::thread(&Extraction::Run, this, iso_path, image, destination, add_on);
}

void Extraction::Cancel() {
  cancel_ = true;
  if (worker_.joinable()) worker_.join();
}

Extraction::Progress Extraction::Get() const {
  std::lock_guard lock(mutex_);
  return progress_;
}

void Extraction::Fail(const std::string& path, unsigned long code) {
  std::lock_guard lock(mutex_);
  progress_.state = State::kFailed;
  progress_.error_path = path;
  progress_.error = SystemMessage(code);
}

void Extraction::Run(std::filesystem::path iso_path, iso::Image image, std::filesystem::path destination,
                     std::filesystem::path add_on) {
  // The disc executable last: assets\default.xex appears only when everything else is there.
  std::stable_sort(image.files.begin(), image.files.end(), [](const iso::File& a, const iso::File& b) {
    bool a_last = _stricmp(a.path.c_str(), game::kDiscExecutable) == 0;
    bool b_last = _stricmp(b.path.c_str(), game::kDiscExecutable) == 0;
    return a_last != b_last ? b_last : a.offset < b.offset;  // otherwise in disc order, for sequential reads
  });

  // The add-on's executable takes the disc's place.
  if (!add_on.empty()) std::erase_if(image.files, [](const iso::File& f) { return IsExecutable(f.path); });

  std::vector<std::filesystem::path> written;
  std::filesystem::path partial;
  auto undo = [&] {
    std::error_code ec;
    if (!partial.empty()) std::filesystem::remove(partial, ec);
    for (const auto& file : written) std::filesystem::remove(file, ec);
    // The directories this extraction made, deepest first; remove() leaves one that is not empty (assets\ with its
    // README).
    for (auto it = image.directories.rbegin(); it != image.directories.rend(); ++it) {
      std::filesystem::remove(destination / FromUtf8(*it), ec);
    }
  };

  Handle source;
  if (!iso_path.empty()) {
    source.h = CreateFileW(iso_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  }
  if (!iso_path.empty() && source.h == INVALID_HANDLE_VALUE) {
    Fail(Utf8(iso_path.wstring()), GetLastError());
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(destination, ec);
  for (const std::string& directory : image.directories) {
    std::filesystem::create_directories(destination / FromUtf8(directory), ec);
  }

  constexpr DWORD kChunk = 8 * 1024 * 1024;
  std::unique_ptr<uint8_t[]> buffer(new uint8_t[kChunk]);
  uint64_t done = 0;
  for (const iso::File& file : image.files) {
    std::filesystem::path target = destination / FromUtf8(file.path);
    partial = target;
    partial += L".part";
    {
      std::lock_guard lock(mutex_);
      progress_.current = file.path;
    }
    std::filesystem::create_directories(target.parent_path(), ec);
    Handle out;
    out.h = CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out.h == INVALID_HANDLE_VALUE) {
      Fail(Utf8(target.wstring()), GetLastError());
      partial.clear();
      undo();
      return;
    }
    LARGE_INTEGER position;
    position.QuadPart = LONGLONG(file.offset);
    if (!SetFilePointerEx(source.h, position, nullptr, FILE_BEGIN)) {
      Fail(Utf8(iso_path.wstring()), GetLastError());
      CloseHandle(out.h);
      out.h = INVALID_HANDLE_VALUE;
      undo();
      return;
    }
    uint64_t left = file.size;
    while (left) {
      if (cancel_) {
        CloseHandle(out.h);
        out.h = INVALID_HANDLE_VALUE;
        undo();
        std::lock_guard lock(mutex_);
        progress_.state = State::kCancelled;
        return;
      }
      DWORD chunk = DWORD(std::min<uint64_t>(left, kChunk));
      DWORD read = 0;
      DWORD wrote = 0;
      if (!::ReadFile(source.h, buffer.get(), chunk, &read, nullptr) || read != chunk) {
        Fail(Utf8(iso_path.wstring()), read != chunk && GetLastError() == ERROR_SUCCESS ? ERROR_HANDLE_EOF : GetLastError());
        CloseHandle(out.h);
        out.h = INVALID_HANDLE_VALUE;
        undo();
        return;
      }
      if (!WriteFile(out.h, buffer.get(), chunk, &wrote, nullptr) || wrote != chunk) {
        Fail(Utf8(target.wstring()), GetLastError());
        CloseHandle(out.h);
        out.h = INVALID_HANDLE_VALUE;
        undo();
        return;
      }
      left -= chunk;
      done += chunk;
      std::lock_guard lock(mutex_);
      progress_.done = done;
    }
    CloseHandle(out.h);
    out.h = INVALID_HANDLE_VALUE;
    if (!MoveFileExW(partial.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      Fail(Utf8(target.wstring()), GetLastError());
      undo();
      return;
    }
    partial.clear();
    written.push_back(target);
  }
  if (!add_on.empty()) {
    zip::Archive archive;
    std::string error;
    std::vector<uint8_t> data;
    auto fail = [&](const std::string& path, const std::string& message) {
      undo();
      std::lock_guard lock(mutex_);
      progress_.state = State::kFailed;
      progress_.error_path = path;
      progress_.error = message;
    };
    if (!archive.Open(add_on, &error)) {
      fail(Utf8(add_on.wstring()), error);
      return;
    }
    // Its executable last, as the disc's.
    std::vector<zip::Entry> entries = archive.entries();
    std::stable_partition(entries.begin(), entries.end(), [](const zip::Entry& e) { return !IsExecutable(e.name); });
    for (const zip::Entry& entry : entries) {
      if (entry.directory()) continue;
      if (cancel_) {
        undo();
        std::lock_guard lock(mutex_);
        progress_.state = State::kCancelled;
        return;
      }
      {
        std::lock_guard lock(mutex_);
        progress_.current = entry.name;
      }
      if (!SafeName(entry.name) || !archive.Extract(entry, data, &error)) {
        fail(entry.name, error.empty() ? entry.name : error);
        return;
      }
      std::filesystem::path target = destination / FromUtf8(entry.name);
      partial = target;
      partial += L".part";
      std::filesystem::create_directories(target.parent_path(), ec);
      {
        Handle out;
        out.h = CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        DWORD wrote = 0;
        if (out.h == INVALID_HANDLE_VALUE ||
            !WriteFile(out.h, data.data(), DWORD(data.size()), &wrote, nullptr) || wrote != data.size()) {
          const DWORD code = GetLastError();
          if (out.h != INVALID_HANDLE_VALUE) CloseHandle(out.h);
          out.h = INVALID_HANDLE_VALUE;
          fail(Utf8(target.wstring()), SystemMessage(code));
          return;
        }
      }
      // A file that was there before is not this extraction's to remove.
      const bool there = std::filesystem::exists(target, ec);
      if (!MoveFileExW(partial.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD code = GetLastError();
        fail(Utf8(target.wstring()), SystemMessage(code));
        return;
      }
      partial.clear();
      if (!there) written.push_back(target);
      done += entry.size;
      std::lock_guard lock(mutex_);
      progress_.done = done;
    }
  }
  std::lock_guard lock(mutex_);
  progress_.current.clear();
  progress_.state = State::kDone;
}

}  // namespace launcher
