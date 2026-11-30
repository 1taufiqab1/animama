// The Wayland backend against a fake desktop portal. A private session bus is
// started for the test, a fake `org.freedesktop.portal.Desktop` answers on
// it, and the real client in hook_linux_portal.cc is driven through each way
// a desktop can answer. No real portal, compositor or input is involved.
#include "../src/hook_linux_portal.h"

#include <gio/gio.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr char kPortalPath[] = "/org/freedesktop/portal/desktop";
constexpr char kShortcuts[] = "org.freedesktop.portal.GlobalShortcuts";
constexpr char kShortcutId[] = "press-to-talk";

constexpr char kInterfaces[] = R"xml(<node>
  <interface name="org.freedesktop.portal.GlobalShortcuts">
    <method name="CreateSession">
      <arg type="a{sv}" direction="in"/><arg type="o" direction="out"/>
    </method>
    <method name="BindShortcuts">
      <arg type="o" direction="in"/><arg type="a(sa{sv})" direction="in"/>
      <arg type="s" direction="in"/><arg type="a{sv}" direction="in"/>
      <arg type="o" direction="out"/>
    </method>
    <property name="version" type="u" access="read"/>
  </interface>
  <interface name="org.freedesktop.host.portal.Registry">
    <method name="Register">
      <arg type="s" direction="in"/><arg type="a{sv}" direction="in"/>
    </method>
  </interface>
  <interface name="org.freedesktop.portal.Session">
    <method name="Close"/>
  </interface>
</node>)xml";

unsigned assertions = 0;

void Require(bool condition, const std::string &message) {
  ++assertions;
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}

// What the client told its owner, in order, from the client's thread.
std::mutex seen_mutex;
std::vector<std::string> seen;

void See(const std::string &event) {
  {
    std::scoped_lock lock(seen_mutex);
    seen.push_back(event);
  }
  g_main_context_wakeup(nullptr);
}

std::string Seen() {
  std::scoped_lock lock(seen_mutex);
  std::string joined;
  for (const std::string &event : seen)
    joined += (joined.empty() ? "" : " | ") + event;
  return joined;
}

bool Saw(const std::string &event) {
  std::scoped_lock lock(seen_mutex);
  for (const std::string &entry : seen)
    if (entry == event)
      return true;
  return false;
}

// Run the fake portal's side of the conversation until `done`, or give up.
template <typename Predicate> bool WaitFor(Predicate done, int milliseconds) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(milliseconds);
  while (!done()) {
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    g_main_context_iteration(nullptr, FALSE);
    g_usleep(1000);
  }
  return true;
}

void Settle(int milliseconds) {
  WaitFor([] { return false; }, milliseconds);
}

struct FakePortal {
  // How this desktop behaves.
  bool owns_name = true;
  bool offers_shortcuts = true;
  bool answers_session = true;
  guint32 bind_code = 0;
  std::string trigger_description = "Ctrl+`";

  // What the client asked of it.
  std::string registered;
  std::string preferred_trigger;
  std::string description;
  std::string client;
  std::string session;
  std::string session_request;
  int sessions = 0;
  int binds = 0;
  bool session_closed = false;

  GDBusConnection *connection = nullptr;
  GDBusNodeInfo *node = nullptr;
};

std::string PathPart(const char *unique_name) {
  std::string part;
  for (const char *letter = unique_name + 1; *letter; ++letter)
    part += *letter == '.' ? '_' : *letter;
  return part;
}

void Respond(FakePortal *fake, const std::string &request, guint32 code,
             GVariant *results) {
  g_dbus_connection_emit_signal(
      fake->connection, fake->client.c_str(), request.c_str(),
      "org.freedesktop.portal.Request", "Response",
      g_variant_new("(u@a{sv})", code, results), nullptr);
}

GVariant *SessionResults(const FakePortal *fake) {
  GVariantBuilder results;
  g_variant_builder_init(&results, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&results, "{sv}", "session_handle",
                        g_variant_new_string(fake->session.c_str()));
  return g_variant_builder_end(&results);
}

GVariant *Shortcuts(const std::string &trigger_description, bool present) {
  GVariantBuilder shortcuts;
  g_variant_builder_init(&shortcuts, G_VARIANT_TYPE("a(sa{sv})"));
  if (present) {
    GVariantBuilder properties;
    g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&properties, "{sv}", "description",
                          g_variant_new_string("Press to talk (hold)"));
    g_variant_builder_add(&properties, "{sv}", "trigger_description",
                          g_variant_new_string(trigger_description.c_str()));
    g_variant_builder_add(&shortcuts, "(sa{sv})", kShortcutId, &properties);
  }
  return g_variant_builder_end(&shortcuts);
}

void OnCall(GDBusConnection *connection, const char *sender, const char *,
            const char *, const char *method, GVariant *parameters,
            GDBusMethodInvocation *invocation, gpointer data);

const GDBusInterfaceVTable kCalls = {
    OnCall,
    [](GDBusConnection *, const char *, const char *, const char *,
       const char *, GError **, gpointer) -> GVariant * {
      return g_variant_new_uint32(2);
    },
    nullptr,
    {nullptr},
};

void OnCall(GDBusConnection *connection, const char *sender, const char *,
            const char *, const char *method, GVariant *parameters,
            GDBusMethodInvocation *invocation, gpointer data) {
  auto *fake = static_cast<FakePortal *>(data);
  const std::string name = method;
  fake->client = sender;
  if (name == "Register") {
    const char *id = nullptr;
    g_variant_get_child(parameters, 0, "&s", &id);
    fake->registered = id;
    g_dbus_method_invocation_return_value(invocation, nullptr);
  } else if (name == "CreateSession") {
    GVariant *options = g_variant_get_child_value(parameters, 0);
    const char *token = "";
    const char *session_token = "";
    g_variant_lookup(options, "handle_token", "&s", &token);
    g_variant_lookup(options, "session_handle_token", "&s", &session_token);
    const std::string part = PathPart(sender);
    fake->session_request =
        std::string(kPortalPath) + "/request/" + part + "/" + token;
    fake->session =
        std::string(kPortalPath) + "/session/" + part + "/" + session_token;
    ++fake->sessions;
    g_variant_unref(options);
    g_dbus_connection_register_object(
        connection, fake->session.c_str(), fake->node->interfaces[2], &kCalls,
        fake, nullptr, nullptr);
    g_dbus_method_invocation_return_value(
        invocation, g_variant_new("(o)", fake->session_request.c_str()));
    if (fake->answers_session)
      Respond(fake, fake->session_request, 0, SessionResults(fake));
  } else if (name == "BindShortcuts") {
    GVariant *shortcuts = g_variant_get_child_value(parameters, 1);
    GVariant *options = g_variant_get_child_value(parameters, 3);
    const char *id = nullptr;
    GVariant *properties = nullptr;
    g_variant_get_child(shortcuts, 0, "(&s@a{sv})", &id, &properties);
    const char *text = "";
    if (g_variant_lookup(properties, "preferred_trigger", "&s", &text))
      fake->preferred_trigger = text;
    if (g_variant_lookup(properties, "description", "&s", &text))
      fake->description = text;
    const char *token = "";
    g_variant_lookup(options, "handle_token", "&s", &token);
    const std::string request = std::string(kPortalPath) + "/request/" +
                                PathPart(sender) + "/" + token;
    ++fake->binds;
    g_variant_unref(properties);
    g_variant_unref(options);
    g_variant_unref(shortcuts);
    g_dbus_method_invocation_return_value(
        invocation, g_variant_new("(o)", request.c_str()));
    GVariantBuilder results;
    g_variant_builder_init(&results, G_VARIANT_TYPE("a{sv}"));
    if (fake->bind_code == 0)
      g_variant_builder_add(&results, "{sv}", "shortcuts",
                            Shortcuts(fake->trigger_description, true));
    Respond(fake, request, fake->bind_code, g_variant_builder_end(&results));
  } else if (name == "Close") {
    fake->session_closed = true;
    g_dbus_method_invocation_return_value(invocation, nullptr);
  }
}

void StartFake(FakePortal *fake, const char *address) {
  GError *error = nullptr;
  fake->connection = g_dbus_connection_new_for_address_sync(
      address,
      static_cast<GDBusConnectionFlags>(
          G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, &error);
  Require(fake->connection != nullptr, "the fake portal reaches the test bus");
  fake->node = g_dbus_node_info_new_for_xml(kInterfaces, &error);
  Require(fake->node != nullptr, "the fake portal's interfaces parse");
  // interfaces[0] is GlobalShortcuts, [1] the Registry, [2] the Session.
  if (fake->offers_shortcuts)
    g_dbus_connection_register_object(fake->connection, kPortalPath,
                                      fake->node->interfaces[0], &kCalls, fake,
                                      nullptr, nullptr);
  g_dbus_connection_register_object(fake->connection, kPortalPath,
                                    fake->node->interfaces[1], &kCalls, fake,
                                    nullptr, nullptr);
  if (!fake->owns_name)
    return;
  GVariant *owned = g_dbus_connection_call_sync(
      fake->connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "RequestName",
      g_variant_new("(su)", "org.freedesktop.portal.Desktop", 0u),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &error);
  Require(owned != nullptr, "the fake portal takes the portal's name");
  g_variant_unref(owned);
}

void StopFake(FakePortal *fake) {
  PortalStopHook();
  g_dbus_connection_close_sync(fake->connection, nullptr, nullptr);
  g_object_unref(fake->connection);
  g_dbus_node_info_unref(fake->node);
  std::scoped_lock lock(seen_mutex);
  seen.clear();
}

void Signal(FakePortal *fake, const char *member, const std::string &session,
            const char *id) {
  GVariantBuilder options;
  g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
  g_dbus_connection_emit_signal(
      fake->connection, fake->client.c_str(), kPortalPath, kShortcuts, member,
      g_variant_new("(osta{sv})", session.c_str(), id, guint64{1}, &options),
      nullptr);
}

HookConfig Binding(const std::string &code, bool ctrl) {
  HookConfig config;
  config.code = code;
  config.ctrl = ctrl;
  return config;
}

void Start(const HookConfig &config) {
  std::string error;
  const bool started = PortalStartHook(
      config, [](bool down) { See(down ? "down" : "up"); },
      [](const std::string &state, const std::string &detail) {
        See(state + ":" + detail);
      },
      &error);
  Require(started, "the binding is asked for: " + error);
}

void Expect(const std::string &event, const std::string &when) {
  Require(WaitFor([&event] { return Saw(event); }, 3000),
          when + ": expected \"" + event + "\", saw \"" + Seen() + "\"");
}

} // namespace

int main() {
  GTestDBus *bus = g_test_dbus_new(G_TEST_DBUS_NONE);
  // Starts a private dbus-daemon and points the session bus variable at it.
  g_test_dbus_up(bus);
  const char *address = g_test_dbus_get_bus_address(bus);

  {
    // A desktop that binds the key and names it.
    FakePortal fake;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("bound:Ctrl+`", "a bind the desktop accepts");
    Require(fake.registered == "com.animama.desktop",
            "the app registers its ID before anything else");
    Require(fake.preferred_trigger == "CTRL+grave",
            "the recorded key is offered as the preferred trigger, got " +
                fake.preferred_trigger);
    Require(fake.description == "Press to talk (hold)",
            "the shortcut carries a description for the desktop's dialog");
    Require(fake.sessions == 1 && fake.binds == 1, "one session, bound once");

    Signal(&fake, "Activated", fake.session, kShortcutId);
    Expect("down", "the key pressed");
    // A desktop may repeat the press while the key is held.
    Signal(&fake, "Activated", fake.session, kShortcutId);
    Signal(&fake, "Deactivated", fake.session, kShortcutId);
    Expect("up", "the key released");
    Require(Seen() == "bound:Ctrl+` | down | up",
            "one down and one up for a held key, saw " + Seen());

    // Another shortcut, or another session's, is not this binding.
    Signal(&fake, "Activated", fake.session, "something-else");
    Signal(&fake, "Activated", fake.session + "x", kShortcutId);
    Signal(&fake, "Deactivated", fake.session, kShortcutId);
    Settle(150);
    Require(Seen() == "bound:Ctrl+` | down | up",
            "other shortcuts and sessions are ignored, saw " + Seen());

    // The desktop rebinds the key in its own settings.
    g_dbus_connection_emit_signal(
        fake.connection, fake.client.c_str(), kPortalPath, kShortcuts,
        "ShortcutsChanged",
        g_variant_new("(o@a(sa{sv}))", fake.session.c_str(),
                      Shortcuts("F9", true)),
        nullptr);
    Expect("bound:F9", "the desktop changes the key");

    // Stopping while held releases the hold and closes the session.
    Signal(&fake, "Activated", fake.session, kShortcutId);
    Require(WaitFor([] { return Seen().ends_with("| down"); }, 3000),
            "held again before the stop, saw " + Seen());
    PortalStopHook();
    Require(Seen().ends_with("| down | up"),
            "a stop releases a held binding, saw " + Seen());
    Require(WaitFor([&fake] { return fake.session_closed; }, 3000),
            "a stop closes the portal session");
    StopFake(&fake);
  }

  {
    // A desktop that binds the key in its own configuration names none.
    FakePortal fake;
    fake.trigger_description = "";
    StartFake(&fake, address);
    Start(Binding("F8", false));
    Expect("bound:", "a bind without a description");
    Require(fake.preferred_trigger == "F8", "a bare key is offered as it is");
    StopFake(&fake);
  }

  {
    // The person dismisses the desktop's dialog.
    FakePortal fake;
    fake.bind_code = 1;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("unavailable:not_bound", "a bind the person declines");
    Signal(&fake, "Activated", fake.session, kShortcutId);
    Settle(150);
    Require(Seen() == "unavailable:not_bound",
            "nothing fires for a binding that was declined, saw " + Seen());
    StopFake(&fake);
  }

  {
    // The desktop withdraws a binding it had made: by removing the shortcut,
    // or by closing the session.
    FakePortal fake;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("bound:Ctrl+`", "bound before it is withdrawn");
    Signal(&fake, "Activated", fake.session, kShortcutId);
    Expect("down", "held before it is withdrawn");
    g_dbus_connection_emit_signal(
        fake.connection, fake.client.c_str(), kPortalPath, kShortcuts,
        "ShortcutsChanged",
        g_variant_new("(o@a(sa{sv}))", fake.session.c_str(),
                      Shortcuts("", false)),
        nullptr);
    Expect("unavailable:not_bound", "the shortcut removed by the desktop");
    Require(Seen() == "bound:Ctrl+` | down | up | unavailable:not_bound",
            "a withdrawn binding releases its hold first, saw " + Seen());
    StopFake(&fake);
  }

  {
    FakePortal fake;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("bound:Ctrl+`", "bound before the session closes");
    GVariantBuilder details;
    g_variant_builder_init(&details, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_emit_signal(
        fake.connection, fake.client.c_str(), fake.session.c_str(),
        "org.freedesktop.portal.Session", "Closed",
        g_variant_new("(a{sv})", &details), nullptr);
    Expect("unavailable:not_bound", "the session closed by the desktop");
    StopFake(&fake);
  }

  {
    // A desktop whose portal has no global shortcuts.
    FakePortal fake;
    fake.offers_shortcuts = false;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("unavailable:no_portal", "a portal without the interface");
    Require(fake.sessions == 0, "no session is asked of such a portal");
    StopFake(&fake);
  }

  {
    // No portal service at all.
    FakePortal fake;
    fake.owns_name = false;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("unavailable:no_portal", "no portal on the bus");
    StopFake(&fake);
  }

  {
    // A portal that takes the call and never answers it.
    FakePortal fake;
    fake.answers_session = false;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Expect("failed:The desktop portal did not answer.", "a silent portal");
    // An answer after the deadline must not bind a hook reported as failed.
    Respond(&fake, fake.session_request, 0, SessionResults(&fake));
    Settle(200);
    Require(fake.binds == 0 && Seen() ==
                                   "failed:The desktop portal did not answer.",
            "a late answer is ignored, saw " + Seen());
    StopFake(&fake);
  }

  {
    // Stopping in the middle of the handshake returns at once and reports
    // nothing more: the app may be quitting.
    FakePortal fake;
    fake.answers_session = false;
    StartFake(&fake, address);
    Start(Binding("Backquote", true));
    Require(WaitFor([&fake] { return fake.sessions == 1; }, 3000),
            "the session was asked for");
    const auto before = std::chrono::steady_clock::now();
    PortalStopHook();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - before);
    Require(waited.count() < 250, "a stop does not wait for the portal");
    Settle(ANIMAMA_PORTAL_TIMEOUT_MS + 200);
    Require(Seen().empty(), "a stopped hook reports nothing, saw " + Seen());
    StopFake(&fake);
  }

  {
    // The portal binds keys only, and only keys it has a name for.
    std::string error;
    HookConfig mouse;
    mouse.mouse = true;
    mouse.button = 4;
    Require(!PortalStartHook(mouse, [](bool) {}, nullptr, &error) &&
                error.find("keyboard keys only") != std::string::npos,
            "a mouse binding is refused with its reason");
    error.clear();
    Require(!PortalStartHook(Binding("NotAKey", false), [](bool) {}, nullptr,
                             &error) &&
                !error.empty(),
            "an unknown key is refused");
  }

  g_test_dbus_down(bus);
  g_object_unref(bus);
  std::cout << "hook_linux_portal_test: " << assertions
            << " assertions passed\n";
  return 0;
}
