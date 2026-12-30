// The DLC page's import of other rhythm games' songs (game::kSongImporter): the game's converter, a program beside the
// launcher, turns a library of them into an installed package (dlc.h's InstalledDlc) and tells on its output how far it
// is. A library imported before is brought up to date: only its new and changed songs are converted. Until the converter
// says "finishing" the package that was there is left alone, so an import can be stopped.

#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace launcher {

class SongImport {
 public:
  enum class State { kIdle, kRunning, kDone };
  struct Progress {
    State state = State::kIdle;
    bool finishing = false;
    int total = 0;  // the songs to convert; 0 while the library is looked through
    int done = 0;
    std::string current;  // the last one's folder, UTF-8
    // The result, of all the libraries together.
    bool cancelled = false;
    std::string error;   // none, write, busy, running or other; empty: it went well
    std::string detail;  // other: the system's words
    int songs = 0, added = 0, gone = 0, failed = 0;
  };

  ~SongImport();
  static bool Available(const std::filesystem::path& exe_dir);
  void Start(const std::filesystem::path& exe_dir, std::vector<std::filesystem::path> libraries);
  // Stops it, but not in its last step, a few seconds long. Get tells when it is over.
  void Cancel();
  Progress Get() const;
  // Back to kIdle once its result has been taken.
  void Reset();
  // Puts right what an import left that ended with the computer or by force. Quick when there is nothing.
  static void Mend(const std::filesystem::path& exe_dir);

 private:
  void Run(std::filesystem::path exe_dir, std::vector<std::filesystem::path> libraries);

  std::thread worker_;
  mutable std::mutex mutex_;
  Progress progress_;
  bool cancel_ = false;
  void* process_ = nullptr;
};

// The songs an import could not convert, each "folder: why" (its import.tsv), of every imported package.
std::vector<std::string> SongsNotImported(const std::filesystem::path& exe_dir);

}  // namespace launcher
