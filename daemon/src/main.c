/* SPDX-License-Identifier: MIT */
/* fanbard: privileged fan daemon. D-Bus front end, polkit checks, systemd
 * notify/watchdog, suspend handling, and the 2 s control-loop timer. */
#include "engine.h"

#include <errno.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define BUS_NAME "io.github.trongio.Fanbar"
#define OBJ_PATH "/io/github/trongio/Fanbar"
#define IFACE "io.github.trongio.Fanbar1"
#define POLKIT_ACTION "io.github.trongio.fanbar.control"
#define VERSION "1.1.0"

static const char introspection_xml[] =
	"<node>"
	" <interface name='" IFACE "'>"
	"  <method name='GetState'><arg type='s' name='json' direction='out'/></method>"
	"  <method name='SetProfile'><arg type='s' name='profile' direction='in'/></method>"
	"  <method name='SetFixed'><arg type='u' name='percent' direction='in'/></method>"
	"  <method name='SetCurve'><arg type='s' name='fan_id' direction='in'/>"
	"   <arg type='s' name='points' direction='in'/></method>"
	"  <method name='SetLabel'><arg type='s' name='fan_id' direction='in'/>"
	"   <arg type='s' name='label' direction='in'/></method>"
	"  <signal name='ProfileChanged'><arg type='s' name='profile'/></signal>"
	"  <signal name='StateChanged'><arg type='s' name='json'/></signal>"
	"  <property name='Version' type='s' access='read'/>"
	" </interface>"
	"</node>";

static struct {
	FbEngine *eng;
	GMainLoop *loop;
	GDBusConnection *bus;
	GDBusNodeInfo *intro;
	guint reg_id, own_id, sleep_sub, tick_src;
	bool session, ready, restored;
	int exit_code;
} D;

/* ---------- systemd notify (no libsystemd needed) ---------- */

static void sd_notify_msg(const char *msg)
{
	const char *path = g_getenv("NOTIFY_SOCKET");
	if (!path || !*path)
		return;
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	size_t len = strlen(path);
	if (len >= sizeof sa.sun_path)
		return;
	memcpy(sa.sun_path, path, len);
	if (sa.sun_path[0] == '@')
		sa.sun_path[0] = '\0';
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	sendto(fd, msg, strlen(msg), MSG_NOSIGNAL, (struct sockaddr *)&sa,
	       (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len));
	close(fd);
}

/* ---------- signals out ---------- */

static void emit(const char *name, const char *arg)
{
	if (!D.bus)
		return;
	g_dbus_connection_emit_signal(D.bus, NULL, OBJ_PATH, IFACE, name,
				      g_variant_new("(s)", arg), NULL);
}

static void publish(bool profile_changed)
{
	g_autofree char *json = fb_engine_json(D.eng);
	if (profile_changed)
		emit("ProfileChanged", fb_profile_name(fb_engine_profile(D.eng)));
	emit("StateChanged", json);
}

static gboolean on_tick(gpointer data)
{
	(void)data;
	sd_notify_msg("WATCHDOG=1");
	if (fb_engine_tick(D.eng))
		publish(false);
	return G_SOURCE_CONTINUE;
}

/* ---------- polkit ---------- */

typedef struct {
	GDBusMethodInvocation *inv;
} Pending;

static void dispatch(GDBusMethodInvocation *inv)
{
	const char *m = g_dbus_method_invocation_get_method_name(inv);
	GVariant *p = g_dbus_method_invocation_get_parameters(inv);
	GError *err = NULL;
	FbProfile before = fb_engine_profile(D.eng);
	bool ok = false;

	if (!strcmp(m, "SetProfile")) {
		const char *s;
		g_variant_get(p, "(&s)", &s);
		ok = fb_engine_set_profile(D.eng, s, &err);
	} else if (!strcmp(m, "SetFixed")) {
		guint32 v;
		g_variant_get(p, "(u)", &v);
		ok = fb_engine_set_fixed(D.eng, v > 100 ? 101 : (int)v, &err);
	} else if (!strcmp(m, "SetCurve")) {
		const char *id, *pts;
		g_variant_get(p, "(&s&s)", &id, &pts);
		ok = fb_engine_set_curve(D.eng, id, pts, &err);
	} else if (!strcmp(m, "SetLabel")) {
		const char *id, *label;
		g_variant_get(p, "(&s&s)", &id, &label);
		ok = fb_engine_set_label(D.eng, id, label, &err);
	} else {
		g_set_error(&err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "unknown method %s", m);
	}
	if (!ok) {
		g_dbus_method_invocation_return_error_literal(inv, G_DBUS_ERROR,
							      G_DBUS_ERROR_INVALID_ARGS,
							      err ? err->message : "failed");
		g_clear_error(&err);
		return;
	}
	g_dbus_method_invocation_return_value(inv, NULL);
	publish(before != fb_engine_profile(D.eng) || !strcmp(m, "SetProfile"));
}

static void on_polkit_reply(GObject *src, GAsyncResult *res, gpointer data)
{
	Pending *pd = data;
	GError *err = NULL;
	g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	gboolean authorized = FALSE, challenge = FALSE;
	if (r) {
		g_autoptr(GVariant) details = NULL;
		g_variant_get(r, "((bb@a{ss}))", &authorized, &challenge, &details);
	} else {
		g_warning("polkit check failed: %s", err->message);
		g_clear_error(&err);
	}
	if (authorized)
		dispatch(pd->inv);
	else
		g_dbus_method_invocation_return_dbus_error(
			pd->inv, "org.freedesktop.DBus.Error.AccessDenied",
			"Not authorized to control fans (polkit action " POLKIT_ACTION ")");
	g_object_unref(pd->inv);
	g_free(pd);
}

static void check_auth(GDBusMethodInvocation *inv)
{
	if (D.session) {
		dispatch(inv);
		return;
	}
	GVariantBuilder subj;
	g_variant_builder_init(&subj, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&subj, "{sv}", "name",
			      g_variant_new_string(g_dbus_method_invocation_get_sender(inv)));
	GVariantBuilder details;
	g_variant_builder_init(&details, G_VARIANT_TYPE("a{ss}"));
	Pending *pd = g_new0(Pending, 1);
	pd->inv = g_object_ref(inv);
	g_dbus_connection_call(D.bus, "org.freedesktop.PolicyKit1",
			       "/org/freedesktop/PolicyKit1/Authority",
			       "org.freedesktop.PolicyKit1.Authority", "CheckAuthorization",
			       g_variant_new("((sa{sv})sa{ss}us)", "system-bus-name", &subj,
					     POLKIT_ACTION, &details,
					     1u /* AllowUserInteraction */, ""),
			       G_VARIANT_TYPE("((bba{ss}))"), G_DBUS_CALL_FLAGS_NONE, 60000, NULL,
			       on_polkit_reply, pd);
}

/* ---------- D-Bus object ---------- */

static void on_method(GDBusConnection *c, const char *sender, const char *path,
		      const char *iface, const char *method, GVariant *params,
		      GDBusMethodInvocation *inv, gpointer data)
{
	(void)c, (void)sender, (void)path, (void)iface, (void)params, (void)data;
	if (!strcmp(method, "GetState")) {
		g_autofree char *json = fb_engine_json(D.eng);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", json));
		return;
	}
	check_auth(inv);
}

static GVariant *on_get_prop(GDBusConnection *c, const char *sender, const char *path,
			     const char *iface, const char *prop, GError **err, gpointer data)
{
	(void)c, (void)sender, (void)path, (void)iface, (void)data;
	if (!strcmp(prop, "Version"))
		return g_variant_new_string(VERSION);
	g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return NULL;
}

static const GDBusInterfaceVTable vtable = { on_method, on_get_prop, NULL, { 0 } };

static gboolean rescan_later(gpointer data)
{
	(void)data;
	fb_engine_rescan(D.eng);
	publish(false);
	return G_SOURCE_REMOVE;
}

static void on_prepare_for_sleep(GDBusConnection *c, const char *sender, const char *path,
				 const char *iface, const char *signal, GVariant *params,
				 gpointer data)
{
	(void)c, (void)sender, (void)path, (void)iface, (void)signal, (void)data;
	gboolean going_down;
	g_variant_get(params, "(b)", &going_down);
	if (!going_down) {
		/* chips may come back with BIOS settings; give resume hooks a moment */
		g_message("resumed from sleep, re-applying in 3 s");
		g_timeout_add_seconds(3, rescan_later, NULL);
	}
}

static void on_bus_acquired(GDBusConnection *c, const char *name, gpointer data)
{
	(void)name, (void)data;
	GError *err = NULL;
	D.bus = c;
	D.reg_id = g_dbus_connection_register_object(c, OBJ_PATH, D.intro->interfaces[0],
						     &vtable, NULL, NULL, &err);
	if (!D.reg_id) {
		g_critical("cannot register object: %s", err->message);
		g_error_free(err);
		D.exit_code = 1;
		g_main_loop_quit(D.loop);
		return;
	}
	if (!D.session)
		D.sleep_sub = g_dbus_connection_signal_subscribe(
			c, "org.freedesktop.login1", "org.freedesktop.login1.Manager",
			"PrepareForSleep", "/org/freedesktop/login1", NULL,
			G_DBUS_SIGNAL_FLAGS_NONE, on_prepare_for_sleep, NULL, NULL);
}

static void on_name_acquired(GDBusConnection *c, const char *name, gpointer data)
{
	(void)c, (void)data;
	g_message("serving %s, %d fans", name, fb_engine_fan_count(D.eng));
	D.ready = true;
	sd_notify_msg("READY=1");
	publish(true);
}

static void on_name_lost(GDBusConnection *c, const char *name, gpointer data)
{
	(void)c, (void)data;
	g_critical("lost or could not own bus name %s (already running?)", name);
	D.exit_code = 1;
	g_main_loop_quit(D.loop);
}

static gboolean on_term(gpointer data)
{
	(void)data;
	g_message("stopping");
	g_main_loop_quit(D.loop);
	return G_SOURCE_REMOVE;
}

static gboolean on_hup(gpointer data)
{
	(void)data;
	fb_engine_rescan(D.eng);
	publish(false);
	return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv)
{
	gboolean list = FALSE, restore = FALSE, session = FALSE, no_nvml = FALSE, version = FALSE;
	g_autofree char *root = NULL, *state_dir = NULL, *config = NULL, *pcq = NULL;
	GOptionEntry entries[] = {
		{ "list", 'l', 0, G_OPTION_ARG_NONE, &list, "List fans and exit (read only)", NULL },
		{ "restore", 0, 0, G_OPTION_ARG_NONE, &restore,
		  "Restore original fan settings and exit", NULL },
		{ "session", 0, 0, G_OPTION_ARG_NONE, &session,
		  "Use the session bus without polkit (testing only)", NULL },
		{ "no-nvml", 0, 0, G_OPTION_ARG_NONE, &no_nvml, "Do not load NVML", NULL },
		{ "sysfs-root", 0, 0, G_OPTION_ARG_FILENAME, &root, "Root of the sysfs tree", "DIR" },
		{ "state-dir", 0, 0, G_OPTION_ARG_FILENAME, &state_dir, "State directory", "DIR" },
		{ "config", 0, 0, G_OPTION_ARG_FILENAME, &config, "Config file", "FILE" },
		{ "pc-quiet-dir", 0, 0, G_OPTION_ARG_FILENAME, &pcq,
		  "pc-quiet.sh backups to import BIOS values from", "DIR" },
		{ "version", 0, 0, G_OPTION_ARG_NONE, &version, "Print version", NULL },
		{ NULL, 0, 0, 0, NULL, NULL, NULL },
	};
	g_autoptr(GOptionContext) ctx = g_option_context_new("- fanbar fan control daemon");
	g_option_context_add_main_entries(ctx, entries, NULL);
	GError *err = NULL;
	if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
		fprintf(stderr, "%s\n", err->message);
		return 2;
	}
	if (version) {
		puts("fanbard " VERSION);
		return 0;
	}

	g_autofree char *tmp_state = NULL;
	if (list && !state_dir) {
		/* --list never writes anything real: back up into a throwaway dir */
		tmp_state = g_dir_make_tmp("fanbar-list-XXXXXX", NULL);
		state_dir = g_strdup(tmp_state);
	}
	FbOptions opt = {
		.sysfs_root = root ? root : "/",
		.state_dir = state_dir ? state_dir : "/var/lib/fanbar",
		.config_path = config ? config : "/etc/fanbar/fanbar.conf",
		.pcquiet_dir = pcq ? pcq : "/var/lib/pc-quiet",
		.use_nvml = !no_nvml,
		.lenient_config = list || restore,
	};
	D.eng = fb_engine_new(&opt, &err);
	if (!D.eng) {
		fprintf(stderr, "fanbard: %s\n", err->message);
		return 1;
	}
	if (list) {
		g_autofree char *s = fb_engine_describe(D.eng);
		fputs(s, stdout);
		fb_engine_free(D.eng);
		if (tmp_state) {
			g_autofree char *a = g_build_filename(tmp_state, "original.ini", NULL);
			g_autofree char *b = g_build_filename(tmp_state, "state.ini", NULL);
			unlink(a);
			unlink(b);
			rmdir(tmp_state);
		}
		return 0;
	}
	if (restore) {
		fb_engine_restore(D.eng);
		fb_engine_free(D.eng);
		g_message("original fan settings restored");
		return 0;
	}

	D.session = session;
	D.loop = g_main_loop_new(NULL, FALSE);
	D.intro = g_dbus_node_info_new_for_xml(introspection_xml, NULL);
	fb_engine_apply(D.eng);

	g_unix_signal_add(SIGTERM, on_term, NULL);
	g_unix_signal_add(SIGINT, on_term, NULL);
	g_unix_signal_add(SIGHUP, on_hup, NULL);
	int ms = fb_engine_interval_ms(D.eng);
	/* whole seconds let GLib batch our wakeup with others on the system */
	D.tick_src = ms % 1000 == 0 ? g_timeout_add_seconds((guint)ms / 1000, on_tick, NULL)
				    : g_timeout_add((guint)ms, on_tick, NULL);
	D.own_id = g_bus_own_name(session ? G_BUS_TYPE_SESSION : G_BUS_TYPE_SYSTEM, BUS_NAME,
				  G_BUS_NAME_OWNER_FLAGS_NONE, on_bus_acquired, on_name_acquired,
				  on_name_lost, NULL, NULL);
	g_main_loop_run(D.loop);

	sd_notify_msg("STOPPING=1");
	fb_engine_restore(D.eng); /* ExecStopPost does this too, for crashes */
	if (D.sleep_sub)
		g_dbus_connection_signal_unsubscribe(D.bus, D.sleep_sub);
	if (D.reg_id)
		g_dbus_connection_unregister_object(D.bus, D.reg_id);
	g_bus_unown_name(D.own_id);
	g_source_remove(D.tick_src);
	fb_engine_free(D.eng);
	g_dbus_node_info_unref(D.intro);
	g_main_loop_unref(D.loop);
	return D.exit_code;
}
