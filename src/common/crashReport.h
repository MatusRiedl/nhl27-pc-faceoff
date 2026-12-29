#ifndef KYTY_COMMON_CRASH_REPORT_H_
#define KYTY_COMMON_CRASH_REPORT_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Crash reports to crosscrease.com, so players do not have to send logs by hand. Windows (and Wine) only.
//
// Start() starts this exe again as a small watcher (kWatchArg) that waits for the game to end. If the game
// crashed, stopped with an error or was closed while frozen, the watcher asks the player once, keeps the
// answer, and sends the report. A second process is used because many crashes end the game without running
// any more of its code (guest stacks, fail-fast, a stack overflow).
//
// What the watcher keeps, in <working folder>/_CrashReports:
//   choice.txt        "on" or "off", the player's answer (delete it to be asked again)
//   last_report.json  exactly what was sent last
//   pending.json      a report that could not be sent or has no answer yet; a later start tries again
//   history.txt       one line per report
//
// KYTY_CRASH_REPORTS: 0 = off, 1 = send without asking, not set or "ask" = ask once.
// Only builds that Faceoff installed (a build.json with a release tag next to the exe) ask or send;
// others need KYTY_CRASH_REPORTS=1. CROSSCREASE_REPORT_URL replaces the address for tests.
namespace Common::CrashReport {

inline constexpr char kWatchArg[] = "--crash-report-watch";

// The watcher. Main() calls it before any start-up and returns its result.
int WatchMain(int argc, char* argv[]) noexcept;

void Start() noexcept;

// What the game process tells its watcher, through shared memory. Safe from any thread and from the
// exception handler: no locks, no allocations. Nothing happens before Start().

// A fatal error of the emulator that ends the process. The first one counts.
void NoteFatal(std::string_view text, const char* file, int line) noexcept;
// An exception no handler took. It may still be handled later, so the watcher only uses it when the
// process ended with this code. `context` is the CONTEXT of the exception.
// `ends_process`: the emulator is about to stop because of it, whatever exit code it then uses. The report
// is about this exception and not about the general error that follows.
void NoteException(uint32_t code, uint64_t address, uint32_t access, uint64_t access_address, const void* context,
                   bool ends_process = false) noexcept;
// The freeze watchdog fired; and the picture moves again.
void NoteFreeze(const char* reason, const char* state) noexcept;
void NoteRunning() noexcept;
// The player closed the game: a crash after this is reported, but never the reason for a question.
void NoteClosing() noexcept;

// ---- parts of the watcher that the tests check -------------------------------------------------------

enum class Kind { None, Exception, Fatal, Freeze, Exit };

// Why the process ended. None: closed by the player, or stopped from outside (Faceoff's Stop, the Task
// Manager and a Windows shutdown all end it with code 1 or a status that is not an error).
// `exception`: one was noted that ends the process.
[[nodiscard]] Kind Classify(uint32_t exit_code, bool exception, bool fatal, bool frozen) noexcept;

// Numbers that change from run to run become '#', so the same error always groups together.
[[nodiscard]] std::string GroupText(std::string_view text);

// Removes host paths, e-mail and IPv4 addresses, secrets after words like "password=", and each of
// `private_words` (the player's names) from the text.
[[nodiscard]] std::string Scrub(std::string_view text, const std::vector<std::string>& private_words);

} // namespace Common::CrashReport

#endif /* KYTY_COMMON_CRASH_REPORT_H_ */
