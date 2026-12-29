// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#ifndef _WIN32

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "credentials/LockedKeyring.h"

#include <gio/gio.h>

#include <atomic>
#include <cstring>
#include <future>
#include <thread>

using namespace std;

namespace inventatory_test {

namespace {

constexpr const char* kService = "/org/freedesktop/secrets";
constexpr const char* kDefaultCollection = "/org/freedesktop/secrets/aliases/default";
constexpr const char* kEntry = "/org/freedesktop/secrets/collection/login/1";
constexpr const char* kQuestion = "/org/freedesktop/secrets/prompt/1";
constexpr const char* kInterfaces =
    "<node><interface name='org.freedesktop.Secret.Service'>"
    "<method name='OpenSession'><arg type='s' direction='in'/><arg type='v' direction='in'/>"
    "<arg type='v' direction='out'/><arg type='o' direction='out'/></method>"
    "<method name='SearchItems'><arg type='a{ss}' direction='in'/><arg type='ao' direction='out'/>"
    "<arg type='ao' direction='out'/></method>"
    "<method name='Unlock'><arg type='ao' direction='in'/><arg type='ao' direction='out'/>"
    "<arg type='o' direction='out'/></method>"
    "<property name='Collections' type='ao' access='read'/></interface>"
    "<interface name='org.freedesktop.Secret.Item'><property name='Locked' type='b' access='read'/>"
    "<property name='Attributes' type='a{ss}' access='read'/><property name='Label' type='s' access='read'/>"
    "<property name='Created' type='t' access='read'/><property name='Modified' type='t' access='read'/></interface>"
    "<interface name='org.freedesktop.Secret.Prompt'><method name='Prompt'><arg type='s' direction='in'/></method>"
    "<method name='Dismiss'/><signal name='Completed'><arg type='b'/><arg type='v'/></signal></interface>"
    "<interface name='org.freedesktop.Secret.Collection'><method name='CreateItem'><arg type='a{sv}' direction='in'/>"
    "<arg type='(oayays)' direction='in'/><arg type='b' direction='in'/><arg type='o' direction='out'/>"
    "<arg type='o' direction='out'/></method></interface></node>";

string lockedAttribute;
atomic<int> questions{0};
bool creating = false;  // The answer to that question has another type. libsecret waits forever for the right one.

GVariant* objectPaths(const char* path) {
  GVariantBuilder builder;
  g_variant_builder_init(&builder, G_VARIANT_TYPE("ao"));
  if (path != nullptr) g_variant_builder_add(&builder, "o", path);
  return g_variant_builder_end(&builder);
}

void answer(GDBusConnection* connection, const gchar*, const gchar*, const gchar*, const gchar* method,
            GVariant* parameters, GDBusMethodInvocation* call, gpointer) {
  if (strcmp(method, "OpenSession") == 0) {
    const gchar* algorithm = nullptr;
    g_variant_get_child(parameters, 0, "&s", &algorithm);
    if (strcmp(algorithm, "plain") != 0) {
      g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.NotSupported", "plain only");
      return;
    }
    g_dbus_method_invocation_return_value(call, g_variant_new("(vo)", g_variant_new_string(""),
                                                              "/org/freedesktop/secrets/session/1"));
  } else if (strcmp(method, "SearchItems") == 0) {
    auto* attributes = g_variant_get_child_value(parameters, 0);
    const gchar* wanted = nullptr;
    const bool match = g_variant_lookup(attributes, "key", "&s", &wanted) != FALSE && lockedAttribute == wanted;
    g_dbus_method_invocation_return_value(call, g_variant_new("(@ao@ao)", objectPaths(nullptr),
                                                              objectPaths(match ? kEntry : nullptr)));
    g_variant_unref(attributes);
  } else if (strcmp(method, "Unlock") == 0) {
    creating = false;
    g_dbus_method_invocation_return_value(call, g_variant_new("(@aoo)", objectPaths(nullptr), kQuestion));
  } else if (strcmp(method, "CreateItem") == 0) {
    g_dbus_method_invocation_return_value(call, g_variant_new("(oo)", "/", kQuestion));
    creating = true;
  } else if (strcmp(method, "Prompt") == 0) {
    g_dbus_method_invocation_return_value(call, nullptr);
    ++questions;
    // The user presses Cancel: dismissed, and nothing is unlocked.
    g_dbus_connection_emit_signal(connection, nullptr, kQuestion, "org.freedesktop.Secret.Prompt", "Completed",
                                  g_variant_new("(bv)", TRUE,
                                                creating ? g_variant_new_object_path("/") : objectPaths(nullptr)),
                                  nullptr);
  } else {
    g_dbus_method_invocation_return_value(call, nullptr);
  }
}

GVariant* property(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* name, GError**, gpointer) {
  if (strcmp(name, "Collections") == 0) return objectPaths(nullptr);
  if (strcmp(name, "Locked") == 0) return g_variant_new_boolean(TRUE);
  if (strcmp(name, "Label") == 0) return g_variant_new_string("");
  if (strcmp(name, "Attributes") == 0) return g_variant_new_array(G_VARIANT_TYPE("{ss}"), nullptr, 0);
  return g_variant_new_uint64(0);
}

}  // namespace

int keyringQuestions() { return questions; }

void startLockedKeyring(const string& attribute) {
  lockedAttribute = attribute;
  static auto* bus = g_test_dbus_new(G_TEST_DBUS_NONE);  // runs until the process ends
  g_test_dbus_up(bus);  // It also sets DBUS_SESSION_BUS_ADDRESS.
  const string address = g_test_dbus_get_bus_address(bus);
  promise<void> ready;
  thread([&ready, address] {
    auto* context = g_main_context_new();
    g_main_context_push_thread_default(context);
    auto* connection = g_dbus_connection_new_for_address_sync(address.c_str(),
                                                              static_cast<GDBusConnectionFlags>(
                                                                  G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                                  G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                                                              nullptr, nullptr, nullptr);
    assert(connection != nullptr);
    auto* node = g_dbus_node_info_new_for_xml(kInterfaces, nullptr);
    assert(node != nullptr);
    static const GDBusInterfaceVTable vtable = {answer, property, nullptr, {nullptr}};
    const char* objects[] = {kService, kEntry, kQuestion, kDefaultCollection};
    for (int index = 0; index < 4; ++index) {
      assert(g_dbus_connection_register_object(connection, objects[index], node->interfaces[index], &vtable, nullptr,
                                               nullptr, nullptr) != 0);
    }
    auto* named = g_dbus_connection_call_sync(connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "RequestName",
                                              g_variant_new("(su)", "org.freedesktop.secrets", 0U), nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr);
    assert(named != nullptr);
    g_variant_unref(named);
    ready.set_value();
    g_main_loop_run(g_main_loop_new(context, FALSE));
  }).detach();
  ready.get_future().wait();
}

}  // namespace inventatory_test

#endif
