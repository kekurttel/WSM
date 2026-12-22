#pragma once
// The user's keyring (Secret Service: GNOME Keyring, KWallet, KeePassXC) through libsecret.
#include <optional>
#include <string>

namespace wsm::platform {

// All three answer false / nullopt at once when no keyring is running; none of them ever prompts
// in a loop. `account` tells one WSM folder's secret from another's.
bool secret_store(const std::string& account, const std::string& label, const std::string& value);
std::optional<std::string> secret_load(const std::string& account);
bool secret_remove(const std::string& account);

} // namespace wsm::platform
