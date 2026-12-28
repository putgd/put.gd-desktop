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
struct WriteService { SecretService parent; };
struct WriteServiceClass { SecretServiceClass parent; };
G_DEFINE_TYPE(WriteService, write_service, SECRET_TYPE_SERVICE)

void promptCompleted(GObject* source, GAsyncResult* result, gpointer data) {
    auto* task = G_TASK(data);
    const auto* expected = static_cast<const GVariantType*>(g_task_get_task_data(task));
    GError* error = nullptr;
    auto* value = secret_prompt_perform_finish(SECRET_PROMPT(source), result, &error);
    if (error) {
        g_task_return_error(task, error);
    } else if (!value || (g_variant_type_equal(expected, G_VARIANT_TYPE_OBJECT_PATH) &&
                          ((g_variant_is_of_type(value, G_VARIANT_TYPE("ao")) && g_variant_n_children(value) == 0) ||
                           (g_variant_is_of_type(value, expected) && g_str_equal(g_variant_get_string(value, nullptr), "/"))))) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Keyring prompt dismissed");
    } else if (!g_variant_is_of_type(value, expected)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unexpected keyring prompt result");
    } else {
        g_task_return_pointer(task, std::exchange(value, nullptr), [](gpointer result) {
            g_variant_unref(static_cast<GVariant*>(result));
        });
    }
    if (value) g_variant_unref(value);
    g_object_unref(task);
}

void requestPrompt(SecretService* service, SecretPrompt* prompt, const GVariantType* expected,
                   GCancellable* cancel, GAsyncReadyCallback callback, gpointer data) {
    auto* task = g_task_new(service, cancel, callback, data);
    g_task_set_task_data(task, g_variant_type_copy(expected), [](gpointer type) {
        g_variant_type_free(static_cast<GVariantType*>(type));
    });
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
    std::function<void(QKeychain::Error)> done;
    QByteArray owner;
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
    if (request->context) request->done(outcome);
}

void serviceOpened(GObject*, GAsyncResult* result, gpointer data) {
    auto request = std::unique_ptr<WriteRequest>(static_cast<WriteRequest*>(data));
    auto* service = secret_service_open_finish(result, nullptr);
    if (!service || !request->context) {
        if (service) g_object_unref(service);
        if (request->context) request->done(QKeychain::OtherError);
        return;
    }
    static const SecretSchema schema = {"org.qt.keychain", SECRET_SCHEMA_DONT_MATCH_NAME,
        {{"user", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"server", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"type", SECRET_SCHEMA_ATTRIBUTE_STRING}}};
    auto* owner = g_dbus_proxy_get_name_owner(G_DBUS_PROXY(service));
    request->owner = QByteArray(owner);
    g_free(owner);
    const auto label = request->name.isEmpty() ? QByteArray("putgd") : request->name + "@putgd";
    auto* attributes = secret_attributes_build(&schema, "user", request->name.constData(), "server", "putgd", "type", "base64", nullptr);
    auto* value = secret_value_new(request->encoded.constData(), request->encoded.size(), "text/plain");
    secret_service_store(service, &schema, attributes, SECRET_COLLECTION_DEFAULT, label.constData(), value,
                         nullptr, storeCompleted, request.release());
    secret_value_unref(value);
    g_hash_table_unref(attributes);
    g_object_unref(service);
}
}

void writeSecretServiceEntry(QObject* context, const QString& name, const QByteArray& bytes,
                             std::function<void(QKeychain::Error)> done) {
    auto* request = new WriteRequest{context, name.toUtf8(), bytes.toBase64(), std::move(done), {}};
    secret_service_open(write_service_get_type(), nullptr, SECRET_SERVICE_NONE, nullptr, serviceOpened, request);
}
}
