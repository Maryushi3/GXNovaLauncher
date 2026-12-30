// See song_import.h.

#include "song_import.h"

#include <windows.h>

#include <chrono>
#include <fstream>
#include <sstream>
#include <string_view>

#include "dlc.h"
#include "game.h"
#include "launcher_log.h"

namespace launcher {

namespace {

std::filesystem::path Importer(const std::filesystem::path& exe_dir) { return exe_dir / game::kSongImporter; }

std::string Utf8(const std::filesystem::path& path) {
  const std::u8string text = path.u8string();
  return {text.begin(), text.end()};
}

// Starts the converter without a window, its output into `output` (null: nowhere). The process, or null.
HANDLE StartImporter(const std::filesystem::path& exe_dir, const std::filesystem::path& library, HANDLE output) {
  // No quotation marks in a path; a backslash at its end ("D:\") would escape the closing one.
  const auto quoted = [](const std::filesystem::path& path) {
    std::wstring text = path.wstring();
    if (text.ends_with(L'\\')) text += L'\\';
    return L"\"" + text + L"\"";
  };
  const std::filesystem::path importer = Importer(exe_dir);
  std::wstring command_line = quoted(importer);
  if (!library.empty()) command_line += L" " + quoted(library);
  command_line += L" --into " + quoted(DlcFolder(exe_dir).parent_path());
  STARTUPINFOW startup = {sizeof(startup)};
  if (output) {
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = output;
  }
  PROCESS_INFORMATION process = {};
  if (!CreateProcessW(importer.c_str(), command_line.data(), nullptr, nullptr, output != nullptr, CREATE_NO_WINDOW, nullptr,
                      exe_dir.c_str(), &startup, &process)) {
    Log("songs: %s not started, error %lu", game::kSongImporter, GetLastError());
    return nullptr;
  }
  CloseHandle(process.hThread);
  return process.hProcess;
}

}  // namespace

SongImport::~SongImport() {
  Cancel();
  if (worker_.joinable()) worker_.join();
}

bool SongImport::Available(const std::filesystem::path& exe_dir) {
  std::error_code ec;
  return *game::kSongImporter && std::filesystem::is_regular_file(Importer(exe_dir), ec);
}

void SongImport::Start(const std::filesystem::path& exe_dir, std::vector<std::filesystem::path> libraries) {
  if (Get().state == State::kRunning || libraries.empty()) return;
  if (worker_.joinable()) worker_.join();
  progress_ = {};
  progress_.state = State::kRunning;
  cancel_ = false;
  worker_ = std::thread(&SongImport::Run, this, exe_dir, std::move(libraries));
}

void SongImport::Cancel() {
  std::lock_guard lock(mutex_);
  if (progress_.state != State::kRunning || progress_.finishing) return;
  cancel_ = true;
  if (process_) TerminateProcess(process_, 1);
}

SongImport::Progress SongImport::Get() const {
  std::lock_guard lock(mutex_);
  return progress_;
}

void SongImport::Reset() {
  std::lock_guard lock(mutex_);
  if (progress_.state == State::kDone) progress_ = {};
}

void SongImport::Mend(const std::filesystem::path& exe_dir) {
  const std::filesystem::path title = DlcFolder(exe_dir).parent_path();
  std::error_code ec;
  if (!std::filesystem::exists(title / "Importing", ec) && !std::filesystem::exists(title / "Import replaced", ec)) return;
  if (!Available(exe_dir)) return;
  if (HANDLE process = StartImporter(exe_dir, {}, nullptr)) {
    WaitForSingleObject(process, INFINITE);
    CloseHandle(process);
    Log("songs: put right what a stopped import had left");
  }
}

void SongImport::Run(std::filesystem::path exe_dir, std::vector<std::filesystem::path> libraries) {
  const auto start = std::chrono::steady_clock::now();
  for (const std::filesystem::path& library : libraries) {
    Log("songs: importing %s", Utf8(library).c_str());
    bool answered = false;
    const auto line_read = [&](const std::string& line) {
      std::istringstream words(line);
      std::string word;
      words >> word;
      std::lock_guard lock(mutex_);
      Progress& p = progress_;
      if (word == "songs") {
        int all = 0;
        words >> all >> p.total;
        p.done = 0;
      } else if (word == "done") {
        words >> p.done;
        std::getline(words >> std::ws, p.current);
        return;
      } else if (word == "finishing") {
        p.finishing = true;
      } else if (word == "ok") {
        int songs = 0, added = 0, gone = 0, failed = 0;
        words >> songs >> added >> gone >> failed;
        p.songs += songs, p.added += added, p.gone += gone, p.failed += failed;
        answered = true;
      } else if (word == "same") {
        int songs = 0, failed = 0;
        words >> songs >> failed;
        p.songs += songs, p.failed += failed;
        answered = true;
      } else if (word == "error") {
        words >> p.error;
        std::getline(words >> std::ws, p.detail);
        answered = true;
      }
      Log("songs: %s", line.c_str());
    };
    HANDLE read = nullptr, write = nullptr, process = nullptr;
    SECURITY_ATTRIBUTES inherited = {sizeof(inherited), nullptr, TRUE};
    if (CreatePipe(&read, &write, &inherited, 0)) {
      SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
      std::lock_guard lock(mutex_);
      if (!cancel_) process_ = process = StartImporter(exe_dir, library, write);
      CloseHandle(write);
    }
    if (process) {
      std::string text;
      char part[4096];
      for (DWORD size = 0; ReadFile(read, part, sizeof(part), &size, nullptr) && size;) {
        text.append(part, size);
        for (size_t end; (end = text.find('\n')) != std::string::npos; text.erase(0, end + 1)) line_read(text.substr(0, end));
      }
      WaitForSingleObject(process, INFINITE);
    }
    if (read) CloseHandle(read);
    std::lock_guard lock(mutex_);
    process_ = nullptr;
    if (process) CloseHandle(process);
    progress_.finishing = false;
    progress_.total = 0;
    if (!answered && !cancel_) {
      progress_.error = "other";
      progress_.detail = game::kSongImporter;
    }
    if (cancel_ || !progress_.error.empty()) break;
  }
  Mend(exe_dir);
  std::lock_guard lock(mutex_);
  progress_.cancelled = cancel_;
  progress_.state = State::kDone;
  Log("songs: the import %s after %.1f s", cancel_ ? "stopped" : progress_.error.empty() ? "done" : "failed",
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}

std::vector<std::string> SongsNotImported(const std::filesystem::path& exe_dir) {
  std::vector<std::string> songs;
  for (const std::filesystem::path& parent : {DlcFolder(exe_dir), DisabledDlcFolder(exe_dir)}) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
      std::error_code there;
      if (!std::filesystem::exists(entry.path() / "import.txt", there)) continue;
      std::ifstream file(entry.path() / "import.tsv", std::ios::binary);
      for (std::string line; std::getline(file, line);) {
        // The state, the song's key, its folder, ...
        const size_t key = line.find('\t'), folder = line.find('\t', key + 1);
        if (folder == std::string::npos) continue;
        std::string why = line.substr(0, key);
        if (why.starts_with("failed: ")) {
          why.erase(0, 8);
        } else if (why != "no audio") {
          continue;
        }
        songs.push_back(line.substr(folder + 1, line.find('\t', folder + 1) - folder - 1) + ": " + why);
      }
    }
  }
  return songs;
}

}  // namespace launcher
