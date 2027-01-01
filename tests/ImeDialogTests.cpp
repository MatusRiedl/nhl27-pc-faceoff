#include "libs/imeDialog.h"
#include "libs/rosterDescription.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace Ime = Libs::Dialog::ImeDialog;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

namespace {

int g_filter_calls = 0;
int g_keyboard_filter_calls = 0;
bool g_block_keyboard = false;
uint16_t g_remap_keyboard = 0;

int32_t KYTY_SYSV_ABI CopyFilter(char16_t *out_text, uint32_t *out_length,
                                 const char16_t *source,
                                 uint32_t source_length) {
  g_filter_calls++;
  CHECK(*out_length >= source_length);
  std::memcpy(out_text, source, source_length * sizeof(char16_t));
  *out_length = source_length;
  return 0;
}

int32_t KYTY_SYSV_ABI SupplementaryFilter(char16_t *out_text,
                                          uint32_t *out_length,
                                          const char16_t *, uint32_t) {
  CHECK(*out_length >= 2);
  out_text[0] = 0xd83d;
  out_text[1] = 0xde00;
  *out_length = 2;
  return 0;
}

int KYTY_SYSV_ABI KeyboardFilter(const Ime::Keycode *source,
                                 uint16_t *out_keycode, uint32_t *out_status,
                                 void *) {
  g_keyboard_filter_calls++;
  if (g_block_keyboard) {
    *out_keycode = 0;
    *out_status = 0;
    return 0;
  }
  if (g_remap_keyboard != 0) {
    *out_keycode = g_remap_keyboard;
    *out_status = source->status;
    return 0;
  }
  return -1;
}

Ime::Param MakeParam(char16_t *text) {
  Ime::Param param{};
  param.user_id = 1000;
  param.type = Ime::Type::Default;
  param.supported_languages = 1;
  param.enter_label = Ime::EnterLabel::Default;
  param.input_text_buffer = text;
  param.max_text_length = 31;
  return param;
}

void TestLayoutAndPanelSize() {
  static_assert(sizeof(Ime::Param) == 0x60);
  static_assert(sizeof(Ime::ExtendedParam) == 0x88);
  static_assert(sizeof(Ime::Result) == 0x10);
  static_assert(sizeof(Ime::PositionAndForm) == 0x1c);

  std::array<char16_t, 32> text{};
  auto param = MakeParam(text.data());
  uint32_t width = 0;
  uint32_t height = 0;
  CHECK(Ime::ImeDialogGetPanelSize(&param, &width, &height) == 0);
  CHECK(width == 793 && height == 528);
  param.option = Ime::OPTION_MULTILINE;
  CHECK(Ime::ImeDialogGetPanelSize(&param, &width, &height) == 0);
  CHECK(width == 793 && height == 628);
  param.option = 0;
  param.type = Ime::Type::Number;
  CHECK(Ime::ImeDialogGetPanelSize(&param, &width, &height) == 0);
  CHECK(width == 370 && height == 522);

  param = MakeParam(text.data());
  param.option = Ime::OPTION_EXT_KEYBOARD;
  Ime::ExtendedParam extended{};
  extended.option = 0x00000400;
  CHECK(Ime::ImeDialogGetPanelSizeExtended(&param, &extended, &width,
                                           &height) == 0);
  CHECK(width == 793 && height == 168);
  param.type = Ime::Type::BasicLatin;
  CHECK(Ime::ImeDialogGetPanelSizeExtended(&param, &extended, &width,
                                           &height) == 0);
  CHECK(width == 793 && height == 103);
}

void TestAcceptLifecycle() {
  std::array<char16_t, 32> text{u'A', u'l', u'i', u'c', u'e'};
  auto param = MakeParam(text.data());
  CHECK(Ime::ImeDialogInit(&param, nullptr) == 0);
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(Ime::ImeDialogInit(nullptr, nullptr) == static_cast<int32_t>(0x80bc0001));

  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));
  CHECK(snapshot.text == u"Alice");
  CHECK(Ime::HostInsertText(snapshot.generation, u" 2"));
  CHECK(Ime::HostBackspace(snapshot.generation));
  CHECK(Ime::HostAccept(snapshot.generation));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Finished));
  CHECK(std::u16string(text.data()) == u"Alice ");

  Ime::Result result{};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(result.endstatus == Ime::EndStatus::Ok);
  CHECK(Ime::ImeDialogTerm() == 0);
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::None));
}

void TestCancelAndAbortRestoreText() {
  for (const auto expected :
       {Ime::EndStatus::UserCanceled, Ime::EndStatus::Aborted}) {
    std::array<char16_t, 32> text{u'o', u'l', u'd'};
    auto param = MakeParam(text.data());
    CHECK(Ime::ImeDialogInit(&param, nullptr) == 0);
    Ime::HostSnapshot snapshot;
    CHECK(Ime::GetHostSnapshot(&snapshot));
    CHECK(Ime::HostInsertText(snapshot.generation, u" value"));
    if (expected == Ime::EndStatus::UserCanceled) {
      CHECK(Ime::HostCancel(snapshot.generation));
    } else {
      CHECK(Ime::ImeDialogAbort() == 0);
    }
    Ime::Result result{};
    CHECK(Ime::ImeDialogGetResult(&result) == 0);
    CHECK(result.endstatus == expected);
    CHECK(std::u16string(text.data()) == u"old");
    CHECK(Ime::ImeDialogTerm() == 0);
  }
}

void TestValidation() {
  std::array<char16_t, 32> text{};
  auto param = MakeParam(text.data());
  param.reserved[0] = 1;
  CHECK(Ime::ImeDialogInit(&param, nullptr) == static_cast<int32_t>(0x80bc0032));
  param.reserved[0] = 0;
  param.max_text_length = Ime::IME_DIALOG_MAX_TEXT_LENGTH + 1;
  CHECK(Ime::ImeDialogInit(&param, nullptr) == static_cast<int32_t>(0x80bc0016));
  CHECK(Ime::ImeDialogGetResult(nullptr) == static_cast<int32_t>(0x80bc0107));

  param = MakeParam(text.data());
  Ime::ExtendedParam extended{};
  extended.ext_keyboard_mode = 0x00000004;
  CHECK(Ime::ImeDialogInit(&param, &extended) == static_cast<int32_t>(0x80bc001c));
  extended = {};
  extended.option = 0x00000200;
  extended.disable_device =
      Ime::DISABLE_DEVICE_CONTROLLER | Ime::DISABLE_DEVICE_EXT_KEYBOARD;
  CHECK(Ime::ImeDialogInit(&param, &extended) == 0);
  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));
  CHECK(snapshot.disable_device == 3);
  CHECK(Ime::ImeDialogAbort() == 0);
  Ime::Result result{};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(Ime::ImeDialogTerm() == 0);
}

void TestFilteringAndInputPolicy() {
  std::array<char16_t, 32> text{u'1'};
  auto param = MakeParam(text.data());
  param.type = Ime::Type::Number;
  param.filter = CopyFilter;
  g_filter_calls = 0;
  CHECK(Ime::ImeDialogInit(&param, nullptr) == 0);
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(g_filter_calls == 0);
  CHECK(Ime::ImeDialogGetResult(nullptr) == static_cast<int32_t>(0x80bc0031));
  CHECK(Ime::ImeDialogTerm() == static_cast<int32_t>(0x80bc0106));
  CHECK(g_filter_calls == 0);

  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));
  CHECK(Ime::HostInsertText(snapshot.generation, u"a2.\n"));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(g_filter_calls == 1);
  CHECK(std::u16string(text.data()) == u"12.");
  CHECK(Ime::HostCancel(snapshot.generation));
  Ime::Result result{};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(Ime::ImeDialogTerm() == 0);
}

void TestExternalKeyboardFilter() {
  std::array<char16_t, 32> text{};
  auto param = MakeParam(text.data());
  Ime::ExtendedParam extended{};
  extended.ext_keyboard_filter = KeyboardFilter;
  CHECK(Ime::ImeDialogInit(&param, &extended) == 0);
  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));

  Ime::ExternalInput input{};
  input.key.status = 3;
  input.key.keycode = 4;
  input.action = Ime::ExternalAction::Text;
  input.text = u"x";
  g_keyboard_filter_calls = 0;
  g_block_keyboard = true;
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, input));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(g_keyboard_filter_calls == 1);
  CHECK(text[0] == u'\0');

  g_block_keyboard = false;
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, std::move(input)));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(g_keyboard_filter_calls == 2);
  CHECK(std::u16string(text.data()) == u"x");

  input = {};
  input.key.status = 3;
  input.key.keycode = 4;
  input.action = Ime::ExternalAction::Text;
  input.text = u"x";
  g_remap_keyboard = 5;
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, std::move(input)));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(g_keyboard_filter_calls == 3);
  CHECK(std::u16string(text.data()) == u"xb");

  input = {};
  input.key.status = 0x00000201;
  input.key.keycode = 4;
  input.action = Ime::ExternalAction::Text;
  input.text = u"x";
  g_remap_keyboard = 50;
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, std::move(input)));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(g_keyboard_filter_calls == 4);
  CHECK(std::u16string(text.data()) == u"xb~");

  input = {};
  input.key.status = 3;
  input.key.keycode = 4;
  input.action = Ime::ExternalAction::Text;
  input.text = u"x";
  g_remap_keyboard = 88;
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, std::move(input)));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Finished));
  CHECK(g_keyboard_filter_calls == 5);
  Ime::Result result{};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(result.endstatus == Ime::EndStatus::Ok);
  CHECK(Ime::ImeDialogTerm() == 0);

  g_remap_keyboard = 0;
  CHECK(Ime::ImeDialogInit(&param, &extended) == 0);
  CHECK(Ime::GetHostSnapshot(&snapshot));

  input = {};
  input.key.status = 1;
  input.key.keycode = 41;
  input.action = Ime::ExternalAction::Cancel;
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, std::move(input)));
  input = {};
  input.key.status = 3;
  input.key.keycode = 4;
  input.action = Ime::ExternalAction::Text;
  input.text = u"ignored";
  CHECK(Ime::HostQueueExternalInput(snapshot.generation, std::move(input)));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Finished));
  CHECK(g_keyboard_filter_calls == 6);
  result = {};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(Ime::ImeDialogTerm() == 0);
}

// FIRE2 ContentShare request with two metadata bytes, a Heat2 DESC and a
// trailing field. Check byte counts independently of the runtime encoder.
std::string RosterRequest(char command, const std::string& value) {
  std::string frame(18, '\0');
  frame[5] = 2;
  frame[6] = 8;
  frame[7] = char(0x85);
  frame[9] = command;
  if (command == 2) frame += "\x9a\xfa\x64\x04\x03\x01";
  frame += "\x92\x5c\xe3\x01";
  auto length = value.size() + 1;
  if (length < 64) {
    frame += char(length);
  } else {
    frame += char(128 + length % 64);
    frame += char(length / 64);
  }
  frame += value;
  frame += '\0';
  frame += "tail";
  frame[2] = char((frame.size() - 18) / 256);
  frame[3] = char(frame.size() - 18);
  return frame;
}

void TestRosterDescription() {
  auto& draft = Libs::RosterDescription::draft;
  auto send = [](std::string_view bytes) { return int(bytes.size()); };
  draft.Send(9, RosterRequest(2, ""), send);
  CHECK(!draft.Editing());
  draft.Enable(true);
  CHECK(!draft.Editing());
  draft.Send(9, RosterRequest(2, ""), send);
  CHECK(draft.Editing());

  // A list can be split across socket reads. The game gets a compact DESC,
  // while F4 and the editor get the full Unicode text from XTXT.
  std::string reply(16, '\0');
  reply[6] = 8;
  reply[7] = char(0x85);
  reply[9] = 2;
  const std::string rows = "short\tFirst\tMontréal – full\nother\tNext\tSecond";
  reply += "\xe3\x4e\x34\x01";
  reply += char(rows.size() + 1);
  reply += rows;
  reply += '\0';
  reply[3] = char(reply.size() - 16);
  draft.Receive(10, reply);
  CHECK(!draft.Navigate(0, true));
  for (char byte : reply) draft.Receive(9, {&byte, 1});
  CHECK(draft.Open(u"short") == u"Montréal – full");
  CHECK(draft.HasPage() && draft.Navigate(0, true) && draft.Visible());
  Libs::RosterDescription::Draft::Entry entry;
  size_t index, count;
  CHECK(draft.Navigate(-1, false));
  CHECK(draft.Current(entry, index, count) && index == 1 && count == 2 && entry.text == u"Second");
  CHECK(draft.Navigate(0, true) && !draft.Visible());
  draft.Options();
  CHECK(!draft.HasPage());
  draft.Back();
  CHECK(draft.HasPage());
  draft.Back();
  CHECK(!draft.HasPage() && !draft.Visible() && !draft.Navigate(0, true));
  draft.Send(9, RosterRequest(2, ""), send);
  CHECK(!draft.Visible() && draft.Open(u"short") == u"short");

  std::array<char16_t, 512> text{};
  auto param = MakeParam(text.data());
  param.max_text_length = 511;
  std::u16string full = u"2026–27 — Montréal’s 50% & (+) / #1";
  full.resize(1021, u'x');
  full += u"END";
  CHECK(Ime::ImeDialogInit(&param, nullptr) == 0);
  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));
  CHECK(snapshot.max_text_length == 1024);
  CHECK(Ime::HostInsertText(snapshot.generation, full));
  Ime::HostInsertText(snapshot.generation, u"extra");
  CHECK(Ime::GetHostSnapshot(&snapshot) && snapshot.text == full);
  CHECK(Ime::HostAccept(snapshot.generation));
  Ime::Result result{};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(Ime::ImeDialogTerm() == 0);
  const auto preview = Common::Utf16ToUtf8(text.data());
  CHECK(preview.size() <= 250 && preview.substr(0, 7) == "2026-27");
  CHECK(preview.find("...") != std::string::npos);
  CHECK(preview.substr(preview.size() - 3) == "END");
  CHECK(Ime::ImeDialogInit(&param, nullptr) == 0);
  CHECK(Ime::GetHostSnapshot(&snapshot) && snapshot.text == full);
  CHECK(Ime::HostBackspace(snapshot.generation));
  CHECK(Ime::HostCancel(snapshot.generation));
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(Ime::ImeDialogTerm() == 0);
  CHECK(Common::Utf16ToUtf8(text.data()) == preview);

  for (char command : {4, 7}) {
    draft.Accept(full);
    const auto request = RosterRequest(command, preview);
    const auto expected = RosterRequest(command, Common::Utf16ToUtf8(full));
    std::string written;
    auto capture = [&](std::string_view data) {
      written.append(data);
      return int(data.size());
    };
    for (auto other : {RosterRequest(3, preview), RosterRequest(command, "other"),
                       request.substr(0, 30)}) {
      written.clear();
      draft.Send(9, other, capture);
      CHECK(written == other);
    }
    written.clear();
    draft.Send(10, request, capture);
    CHECK(written == request);
    written.clear();
    CHECK(draft.Send(9, request, [](auto) { return -1; }) == -1);
    auto partial = [&](std::string_view data) { return capture(data.substr(0, 40)); };
    auto consumed = draft.Send(9, request, partial);
    CHECK(consumed > 0 && size_t(consumed) < request.size());
    CHECK(draft.Send(9, request.substr(consumed), partial) == 1);
    CHECK(written == expected);
    if (command == 7) CHECK(draft.Open(text.data()) == full);
    written.clear();
    draft.Send(9, request, capture);
    CHECK(written == request);
  }
  CHECK(draft.Accept(u"Before\U0001F3D2after\tend") == u"Before?after end");
  CHECK(draft.Accept(std::u16string(250, u'a')).size() == 250);
  CHECK(Common::Utf16ToUtf8(draft.Accept(std::u16string(511, u'é'))).size() <= 250);
  CHECK(draft.Accept(u"2026–27") == u"2026-27");
  CHECK(draft.Open(u"2026-27") == u"2026–27");
  auto browse = RosterRequest(2, "");
  browse[23] = 0; // no creator filter
  draft.Send(9, browse, send);
  CHECK(!draft.Editing());
  CHECK(draft.Open(u"2026-27") == u"2026-27");
  draft.Close(9);
  CHECK(!draft.Editing());
  draft.Enable(false);
}

void TestFilteredCursorBoundary() {
  std::array<char16_t, 8> text{};
  auto param = MakeParam(text.data());
  param.filter = SupplementaryFilter;
  CHECK(Ime::ImeDialogInit(&param, nullptr) == 0);
  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));
  CHECK(Ime::HostInsertText(snapshot.generation, u"x"));
  CHECK(Ime::ImeDialogGetStatus() == static_cast<int>(Ime::Status::Running));
  CHECK(Ime::GetHostSnapshot(&snapshot));
  CHECK(snapshot.cursor == 2);
  CHECK(text[0] == 0xd83d && text[1] == 0xde00 && text[2] == 0);
  CHECK(Ime::HostCancel(snapshot.generation));
  Ime::Result result{};
  CHECK(Ime::ImeDialogGetResult(&result) == 0);
  CHECK(Ime::ImeDialogTerm() == 0);
}

} // namespace

int main() {
  TestLayoutAndPanelSize();
  TestAcceptLifecycle();
  TestCancelAndAbortRestoreText();
  TestValidation();
  TestFilteringAndInputPolicy();
  TestExternalKeyboardFilter();
  TestFilteredCursorBoundary();
  TestRosterDescription();
  return 0;
}
