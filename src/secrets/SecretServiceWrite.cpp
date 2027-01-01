#define SECRET_API_SUBJECT_TO_CHANGE
#include <libsecret/secret.h>

#include "SecretServiceWrite.h"
#include <QPointer>
#include <memory>
#include <utility>

namespace putgd {
namespace {
// libsecret expects an object path when CreateItem requires a prompt. oo7 0.7
// sends an empty array of paths on Cancel, which libsecret may never report to
// its caller. Let libsecret run the prompt, and validate its result before it
// reaches the CreateItem callback. Secret values still go through libsecret.
struct WriteService { SecretService parent; bool unanswered; };
struct WriteServiceClass { SecretServiceClass parent; };
G_DEFINE_TYPE(WriteService, write_service, SECRET_TYPE_SERVICE)

struct PromptObservation {
    GVariantType* expected;
    GDBusConnection* connection;
    guint subscription = 0;
    gboolean dismissed = false;

    ~PromptObservation() {
        if (subscription) g_dbus_connection_signal_unsubscribe(connection, subscription);
        g_object_unref(connection);
        if (expected) g_variant_type_free(expected);
    }
};

void promptCompleted(GObject* source, GAsyncResult* result, gpointer data) {
    auto* task = G_TASK(data);
    const auto* observed = static_cast<const PromptObservation*>(g_task_get_task_data(task));
    GError* error = nullptr;
    auto* value = secret_prompt_perform_finish(SECRET_PROMPT(source), result, &error);
    const auto* expected = observed->expected;
    const bool emptyPaths = value && g_variant_is_of_type(value, G_VARIANT_TYPE("ao")) && g_variant_n_children(value) == 0;
    const bool emptyPath = value && g_variant_is_of_type(value, G_VARIANT_TYPE_OBJECT_PATH) &&
                           g_str_equal(g_variant_get_string(value, nullptr), "/");
    if (error) {
        g_task_return_error(task, error);
    } else if (observed->dismissed || !value || emptyPaths || emptyPath) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Keyring prompt dismissed");
    } else if (expected && !g_variant_is_of_type(value, expected)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unexpected keyring prompt result");
    } else {
        static_cast<WriteService*>(g_task_get_source_object(task))->unanswered = false;
        g_task_return_pointer(task, std::exchange(value, nullptr), [](gpointer result) {
            g_variant_unref(static_cast<GVariant*>(result));
        });
    }
    if (value) g_variant_unref(value);
    g_object_unref(task);
}

void requestPrompt(SecretService* service, SecretPrompt* prompt, const GVariantType* expected,
                   GCancellable* cancel, GAsyncReadyCallback callback, gpointer data) {
    reinterpret_cast<WriteService*>(service)->unanswered = true;
    auto* task = g_task_new(service, cancel, callback, data);
    auto* proxy = G_DBUS_PROXY(prompt);
    auto* connection = g_dbus_proxy_get_connection(proxy);
    auto* observed = new PromptObservation{expected ? g_variant_type_copy(expected) : nullptr, G_DBUS_CONNECTION(g_object_ref(connection))};
    g_task_set_task_data(task, observed, [](gpointer value) { delete static_cast<PromptObservation*>(value); });
    if (auto* owner = g_dbus_proxy_get_name_owner(proxy)) {
        // libsecret's finish API exposes the variant but can discard the
        // dismissal flag. Observe that flag on this exact daemon and prompt.
        observed->subscription = g_dbus_connection_signal_subscribe(
            connection, owner, "org.freedesktop.Secret.Prompt", "Completed", g_dbus_proxy_get_object_path(proxy),
            nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer data) {
                if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(bv)")))
                    g_variant_get_child(parameters, 0, "b", &static_cast<PromptObservation*>(data)->dismissed);
            }, observed, nullptr);
        g_free(owner);
    }
    secret_prompt_perform(prompt, nullptr, nullptr, cancel, promptCompleted, task);
}

GVariant* finishPrompt(SecretService*, GAsyncResult* result, GError** error) {
    return static_cast<GVariant*>(g_task_propagate_pointer(G_TASK(result), error));
}

void write_service_class_init(WriteServiceClass* klass) {
    klass->parent.prompt_async = requestPrompt;
    klass->parent.prompt_finish = finishPrompt;
}

void write_service_init(WriteService*) {}

struct WriteRequest {
    QPointer<QObject> context;
    QByteArray name;
    QByteArray encoded;
    std::function<void(QKeychain::Error, bool)> done;
    QByteArray owner{};
    GCancellable* cancel = g_cancellable_new();
    QMetaObject::Connection destroyed{};

    ~WriteRequest() {
        QObject::disconnect(destroyed);
        if (!encoded.isEmpty()) encoded.fill('\0');
        g_object_unref(cancel);
    }
};

void storeCompleted(GObject* source, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<WriteRequest> request(static_cast<WriteRequest*>(data));
    auto* service = SECRET_SERVICE(source);
    GError* error = nullptr;
    const bool stored = secret_service_store_finish(service, result, &error);
    QKeychain::Error outcome = QKeychain::OtherError;
    if (stored) outcome = QKeychain::NoError;
    else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) outcome = QKeychain::AccessDeniedByUser;
    else if (g_error_matches(error, SECRET_ERROR, SECRET_ERROR_IS_LOCKED)) outcome = QKeychain::AccessDenied;
    g_clear_error(&error);
    // This is a separate libsecret proxy with a session dedicated to this write.
    const auto* path = secret_service_get_session_dbus_path(service);
    if (path && !request->owner.isEmpty()) {
        g_dbus_connection_call(g_dbus_proxy_get_connection(G_DBUS_PROXY(service)), request->owner.constData(), path,
                               "org.freedesktop.Secret.Session", "Close", nullptr, nullptr,
                               G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, nullptr, nullptr, nullptr);
    }
    if (request->context) request->done(outcome, reinterpret_cast<WriteService*>(service)->unanswered);
}

void serviceOpened(GObject*, GAsyncResult* result, gpointer data) {
    auto request = std::unique_ptr<WriteRequest>(static_cast<WriteRequest*>(data));
    auto* service = secret_service_open_finish(result, nullptr);
    if (!service || !request->context) {
        if (service) g_object_unref(service);
        if (request->context) request->done(QKeychain::OtherError, false);
        return;
    }
    static const SecretSchema schema = {"org.qt.keychain", SECRET_SCHEMA_DONT_MATCH_NAME,
        {{"user", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"server", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"type", SECRET_SCHEMA_ATTRIBUTE_STRING}}};
    auto* owner = g_dbus_proxy_get_name_owner(G_DBUS_PROXY(service));
    request->owner = QByteArray(owner);
    g_free(owner);
    auto* attributes = secret_attributes_build(&schema, "user", request->name.constData(), "server", "putgd", "type", "base64", nullptr);
    auto* value = secret_value_new(request->encoded.constData(), request->encoded.size(), "text/plain");
    request->encoded.fill('\0');
    request->encoded.clear();
    auto* operation = request.release();
    secret_service_store(service, &schema, attributes, SECRET_COLLECTION_DEFAULT, "putgd", value,
                         operation->cancel, storeCompleted, operation);
    secret_value_unref(value);
    g_hash_table_unref(attributes);
    g_object_unref(service);
}
}

void writeSecretServiceEntry(QObject* context, const QString& name, const QByteArray& bytes,
                             std::function<void(QKeychain::Error, bool unanswered)> done) {
    auto* request = new WriteRequest{context, name.toUtf8(), bytes.toBase64(), std::move(done)};
    request->destroyed = QObject::connect(context, &QObject::destroyed, [request] { g_cancellable_cancel(request->cancel); });
    secret_service_open(write_service_get_type(), nullptr, SECRET_SERVICE_NONE, request->cancel, serviceOpened, request);
}
}
