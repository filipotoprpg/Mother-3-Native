// single_instance.h -- one running game per battery save, and the few
// messages the game shows outside its own window.
#pragma once

#include <string>

namespace gbarecomp {

// Claims the battery save at `save_path` for this process until it ends. False
// when another running process holds it and did not let go within `wait_ms`
// (a copy that is just closing does). Always true on other systems.
bool claim_save_for_this_process(const std::string& save_path, int wait_ms);

// Brings the window of another running copy of this executable to the front.
bool show_other_instance();

// A message box (UTF-8 text). Does nothing on other systems.
void host_message(const std::string& title, const std::string& text, bool error);
// The same with "try again" / "cancel": true for try again.
bool host_ask_retry(const std::string& title, const std::string& text);

}  // namespace gbarecomp