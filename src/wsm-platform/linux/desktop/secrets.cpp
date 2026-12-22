#include "wsm/platform/secrets.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <libsecret/secret.h>

namespace wsm::platform {
namespace {

const SecretSchema* schema() {
    static const SecretSchema s = [] {
        SecretSchema v{};
        v.name = "io.github.wsm.RuntimePassword";
        v.flags = SECRET_SCHEMA_NONE;
        v.attributes[0] = {"account", SECRET_SCHEMA_ATTRIBUTE_STRING};
        return v;
    }();
    return &s;
}

// libsecret's calls have no time limit: a keyring service that hangs, or one D-Bus is still trying to
// start, is given up on after a few seconds.
class Deadline {
public:
    Deadline() : cancellable_(g_cancellable_new()), timer_([this] {
        std::unique_lock<std::mutex> l(m_);
        if (!cv_.wait_for(l, std::chrono::seconds(5), [this] { return done_; })) g_cancellable_cancel(cancellable_);
    }) {}
    ~Deadline() {
        { std::lock_guard<std::mutex> l(m_); done_ = true; }
        cv_.notify_all();
        timer_.join();
        g_object_unref(cancellable_);
    }
    Deadline(const Deadline&) = delete;
    Deadline& operator=(const Deadline&) = delete;
    GCancellable* get() const { return cancellable_; }

private:
    GCancellable* cancellable_;
    std::mutex m_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread timer_;   // last: it uses the members above
};

// True when `error` was set; frees it.
bool failed(GError*& error) {
    if (!error) return false;
    g_clear_error(&error);
    return true;
}

struct Attributes {
    explicit Attributes(const std::string& account)
        : table(secret_attributes_build(schema(), "account", account.c_str(), nullptr)) {}
    ~Attributes() { g_hash_table_unref(table); }
    Attributes(const Attributes&) = delete;
    Attributes& operator=(const Attributes&) = delete;
    GHashTable* table;
};

// Whether the default keyring is there and open. Storing into a locked or missing one makes the
// service ask for a password, which nobody expects from WSM in the background.
bool keyring_open(GCancellable* cancel) {
    GError* error = nullptr;
    SecretService* service = secret_service_get_sync(SECRET_SERVICE_NONE, cancel, &error);
    if (failed(error) || !service) { if (service) g_object_unref(service); return false; }
    SecretCollection* keyring = secret_collection_for_alias_sync(service, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, &error);
    const bool open = !failed(error) && keyring && !secret_collection_get_locked(keyring);
    if (keyring) g_object_unref(keyring);
    g_object_unref(service);
    return open;
}

} // namespace

bool secret_store(const std::string& account, const std::string& label, const std::string& value) {
    Deadline limit;
    if (!keyring_open(limit.get())) return false;
    GError* error = nullptr;
    const Attributes attributes(account);
    const gboolean ok = secret_password_storev_sync(schema(), attributes.table, SECRET_COLLECTION_DEFAULT, label.c_str(), value.c_str(),
                                                    limit.get(), &error);
    return !failed(error) && ok;
}

std::optional<std::string> secret_load(const std::string& account) {
    Deadline limit;
    GError* error = nullptr;
    SecretService* service = secret_service_get_sync(SECRET_SERVICE_NONE, limit.get(), &error);
    if (failed(error) || !service) { if (service) g_object_unref(service); return std::nullopt; }
    const Attributes attributes(account);
    // Without SECRET_SEARCH_UNLOCK a locked keyring gives an item without its secret, and no prompt.
    GList* items = secret_service_search_sync(service, schema(), attributes.table, SECRET_SEARCH_LOAD_SECRETS, limit.get(), &error);
    std::optional<std::string> found;
    if (!failed(error) && items) {
        if (SecretValue* value = secret_item_get_secret(SECRET_ITEM(items->data))) {
            if (const gchar* text = secret_value_get_text(value)) found = text;
            secret_value_unref(value);
        }
    }
    g_list_free_full(items, g_object_unref);
    g_object_unref(service);
    return found;
}

bool secret_remove(const std::string& account) {
    Deadline limit;
    if (!keyring_open(limit.get())) return false;
    GError* error = nullptr;
    const Attributes attributes(account);
    const gboolean removed = secret_password_clearv_sync(schema(), attributes.table, limit.get(), &error);
    return !failed(error) && removed;
}

} // namespace wsm::platform
