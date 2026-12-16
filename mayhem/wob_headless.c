// wob_headless.c — run the real wob (main -> wob_config_load -> wob_run) against a
// minimal in-process Wayland compositor, so wob's two untrusted inputs can be fuzzed
// without a GPU, a display server or a second process:
//
//   WOB_HEADLESS_STDIN  (target wob-stdin):  wob-stdin  [wob options...] <input>
//       <input> becomes wob's stdin (the "<value> [style]" line protocol); wob runs
//       with a fixed config (written to a private temp dir) that defines styles and
//       an output section, so style lookup, overflow and output matching are reached.
//   WOB_HEADLESS_CONFIG (target wob-config): wob-config [wob options...] <input>
//       <input> is the INI config file (`wob -c <input>`); stdin is a fixed set of
//       lines so the parsed geometry/colours/outputs also drive rendering.
//
// The compositor runs in-process, single-threaded, with libwayland-server and offers what wob
// needs: wl_compositor v4, wl_shm (libwayland-server's own implementation),
// wl_output v4 ("HEADLESS-1") and zwlr_layer_shell_v1. It sends the events a wlroots
// compositor sends: wl_surface.enter, zwlr_layer_surface_v1.configure and frame
// callbacks. The client side is connected through WAYLAND_SOCKET (a socketpair).
//
// Determinism: the harness wraps poll() (environment mock, wob is untouched): before wob
// polls, the compositor reads and answers everything wob sent. There is no second thread,
// so each input always produces the same sequence of events.
//
// With WOB_MOCK_TRACE=1 in the environment, every committed shm buffer is reported on
// stderr as "mock: frame WxH crc=<fnv1a of the pixels>" — mayhem/test.sh uses this as a
// golden-output oracle for the rendered bar.
//
// wob's own `main` is compiled with -Dmain=wob_main. Nothing in wob is changed; state
// is per process (one input per exec).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <wayland-server.h>

#include "wlr-layer-shell-unstable-v1-server-protocol.h"

int wob_main(int argc, char **argv);

static int trace;

// ---------------------------------------------------------------- compositor state

struct mock_surface {
	struct wl_resource *resource;
	struct wl_resource *pending_buffer;
	struct wl_listener pending_buffer_destroy;
	struct wl_list frame_callbacks; // wl_resource links
	struct mock_layer_surface *layer;
	int entered;
};

struct mock_layer_surface {
	struct wl_resource *resource;
	struct mock_surface *surface;
	uint32_t width, height;
	uint32_t configured_width, configured_height;
	int configured;
	uint32_t serial;
};

static struct wl_resource *last_output;

static void
resource_destroy(struct wl_client *client, struct wl_resource *resource)
{
	(void) client;
	wl_resource_destroy(resource);
}

static void
pending_buffer_gone(struct wl_listener *listener, void *data)
{
	(void) data;
	struct mock_surface *s = wl_container_of(listener, s, pending_buffer_destroy);
	s->pending_buffer = NULL;
	wl_list_remove(&s->pending_buffer_destroy.link);
	wl_list_init(&s->pending_buffer_destroy.link);
}

static void
surface_attach(struct wl_client *client, struct wl_resource *resource, struct wl_resource *buffer, int32_t x, int32_t y)
{
	(void) client;
	(void) x;
	(void) y;
	struct mock_surface *s = wl_resource_get_user_data(resource);
	if (s->pending_buffer != NULL) {
		wl_list_remove(&s->pending_buffer_destroy.link);
		wl_list_init(&s->pending_buffer_destroy.link);
	}
	s->pending_buffer = buffer;
	if (buffer != NULL) {
		wl_resource_add_destroy_listener(buffer, &s->pending_buffer_destroy);
	}
}

static void
surface_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{
	(void) c, (void) r, (void) x, (void) y, (void) w, (void) h;
}

static void
callback_unlink(struct wl_resource *resource)
{
	wl_list_remove(wl_resource_get_link(resource));
}

static void
surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct mock_surface *s = wl_resource_get_user_data(resource);
	struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, id);
	if (cb == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(cb, NULL, NULL, callback_unlink);
	wl_list_insert(s->frame_callbacks.prev, wl_resource_get_link(cb));
}

static void
surface_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region)
{
	(void) c, (void) r, (void) region;
}

static void
report_buffer(struct wl_resource *buffer)
{
	struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
	if (shm == NULL) {
		return;
	}
	int32_t w = wl_shm_buffer_get_width(shm), h = wl_shm_buffer_get_height(shm);
	int32_t stride = wl_shm_buffer_get_stride(shm);
	uint32_t crc = 2166136261u;
	wl_shm_buffer_begin_access(shm);
	const uint8_t *data = wl_shm_buffer_get_data(shm);
	for (int32_t y = 0; y < h; y++) {
		const uint8_t *row = data + (size_t) y * (size_t) stride;
		for (int32_t x = 0; x < w * 4; x++) {
			crc = (crc ^ row[x]) * 16777619u;
		}
	}
	wl_shm_buffer_end_access(shm);
	if (trace) {
		fprintf(stderr, "mock: frame %dx%d crc=%08x\n", w, h, crc);
	}
}

static void
surface_commit(struct wl_client *client, struct wl_resource *resource)
{
	(void) client;
	struct mock_surface *s = wl_resource_get_user_data(resource);

	if (s->pending_buffer != NULL) {
		report_buffer(s->pending_buffer);
		wl_buffer_send_release(s->pending_buffer);
		wl_list_remove(&s->pending_buffer_destroy.link);
		wl_list_init(&s->pending_buffer_destroy.link);
		s->pending_buffer = NULL;
	}

	struct mock_layer_surface *l = s->layer;
	if (l != NULL) {
		if (!s->entered && last_output != NULL && wl_resource_get_client(last_output) == wl_resource_get_client(resource)) {
			wl_surface_send_enter(resource, last_output);
			s->entered = 1;
		}
		if (!l->configured || l->width != l->configured_width || l->height != l->configured_height) {
			l->configured = 1;
			l->configured_width = l->width;
			l->configured_height = l->height;
			zwlr_layer_surface_v1_send_configure(l->resource, ++l->serial, l->width, l->height);
		}
	}

	// Answered right away: the poll() wrapper below guarantees wob dispatches this before
	// it reads more stdin, as with a compositor that repaints faster than input arrives.
	struct wl_resource *cb, *tmp;
	wl_resource_for_each_safe (cb, tmp, &s->frame_callbacks) {
		wl_callback_send_done(cb, 0);
		wl_resource_destroy(cb);
	}
}

static void
surface_set_int(struct wl_client *c, struct wl_resource *r, int32_t v)
{
	(void) c, (void) r, (void) v;
}

static void
surface_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
	(void) c, (void) r, (void) x, (void) y;
}

static const struct wl_surface_interface surface_impl = {
	.destroy = resource_destroy,
	.attach = surface_attach,
	.damage = surface_damage,
	.frame = surface_frame,
	.set_opaque_region = surface_region,
	.set_input_region = surface_region,
	.commit = surface_commit,
	.set_buffer_transform = surface_set_int,
	.set_buffer_scale = surface_set_int,
	.damage_buffer = surface_damage,
	.offset = surface_offset,
};

static void
surface_free(struct wl_resource *resource)
{
	struct mock_surface *s = wl_resource_get_user_data(resource);
	struct wl_resource *cb, *tmp;
	wl_resource_for_each_safe (cb, tmp, &s->frame_callbacks) {
		wl_resource_destroy(cb);
	}
	wl_list_remove(&s->pending_buffer_destroy.link);
	if (s->layer != NULL) {
		s->layer->surface = NULL;
	}
	free(s);
}

// region: wob never creates one, but wl_compositor must offer it
static const struct wl_region_interface region_impl = {
	.destroy = resource_destroy,
	.add = surface_damage,
	.subtract = surface_damage,
};

static void
compositor_create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct mock_surface *s = calloc(1, sizeof(*s));
	struct wl_resource *r = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(resource), id);
	if (s == NULL || r == NULL) {
		free(s);
		wl_client_post_no_memory(client);
		return;
	}
	s->resource = r;
	wl_list_init(&s->frame_callbacks);
	wl_list_init(&s->pending_buffer_destroy.link);
	s->pending_buffer_destroy.notify = pending_buffer_gone;
	wl_resource_set_implementation(r, &surface_impl, s, surface_free);
}

static void
compositor_create_region(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct wl_resource *r = wl_resource_create(client, &wl_region_interface, wl_resource_get_version(resource), id);
	if (r == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
	.create_surface = compositor_create_surface,
	.create_region = compositor_create_region,
};

static void
bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	(void) data;
	struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, version, id);
	if (r == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &compositor_impl, NULL, NULL);
}

// ---------------------------------------------------------------- wl_output

static const struct wl_output_interface output_impl = {
	.release = resource_destroy,
};

static void
output_unbind(struct wl_resource *resource)
{
	if (last_output == resource) {
		last_output = NULL;
	}
}

static void
bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	(void) data;
	struct wl_resource *r = wl_resource_create(client, &wl_output_interface, version, id);
	if (r == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &output_impl, NULL, output_unbind);
	wl_output_send_geometry(r, 0, 0, 600, 340, WL_OUTPUT_SUBPIXEL_UNKNOWN, "headless", "headless", WL_OUTPUT_TRANSFORM_NORMAL);
	wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT, 1920, 1080, 60000);
	if (version >= 2) {
		wl_output_send_scale(r, 1);
	}
	if (version >= 4) {
		wl_output_send_name(r, "HEADLESS-1");
		wl_output_send_description(r, "Headless output 1");
	}
	if (version >= 2) {
		wl_output_send_done(r);
	}
	last_output = r;
}

// ---------------------------------------------------------------- wlr-layer-shell

static void
layer_set_size(struct wl_client *c, struct wl_resource *r, uint32_t w, uint32_t h)
{
	(void) c;
	struct mock_layer_surface *l = wl_resource_get_user_data(r);
	l->width = w;
	l->height = h;
}

static void
layer_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t anchor)
{
	(void) c, (void) r, (void) anchor;
}

static void
layer_set_margin(struct wl_client *c, struct wl_resource *r, int32_t t, int32_t ri, int32_t b, int32_t le)
{
	(void) c, (void) r, (void) t, (void) ri, (void) b, (void) le;
}

static void
layer_get_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *popup)
{
	(void) c, (void) r, (void) popup;
}

static void
layer_ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
	(void) c, (void) r, (void) serial;
}

static const struct zwlr_layer_surface_v1_interface layer_surface_impl = {
	.set_size = layer_set_size,
	.set_anchor = layer_set_anchor,
	.set_exclusive_zone = surface_set_int,
	.set_margin = layer_set_margin,
	.set_keyboard_interactivity = layer_set_anchor,
	.get_popup = layer_get_popup,
	.ack_configure = layer_ack_configure,
	.destroy = resource_destroy,
	.set_layer = layer_set_anchor,
};

static void
layer_surface_free(struct wl_resource *resource)
{
	struct mock_layer_surface *l = wl_resource_get_user_data(resource);
	if (l->surface != NULL) {
		l->surface->layer = NULL;
	}
	free(l);
}

static void
layer_shell_get_layer_surface(
	struct wl_client *client, struct wl_resource *resource, uint32_t id, struct wl_resource *surface, struct wl_resource *output, uint32_t layer, const char *namespace
)
{
	(void) output, (void) layer, (void) namespace;
	struct mock_surface *s = wl_resource_get_user_data(surface);
	struct mock_layer_surface *l = calloc(1, sizeof(*l));
	struct wl_resource *r = wl_resource_create(client, &zwlr_layer_surface_v1_interface, wl_resource_get_version(resource), id);
	if (l == NULL || r == NULL) {
		free(l);
		wl_client_post_no_memory(client);
		return;
	}
	l->resource = r;
	l->surface = s;
	s->layer = l;
	wl_resource_set_implementation(r, &layer_surface_impl, l, layer_surface_free);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_impl = {
	.get_layer_surface = layer_shell_get_layer_surface,
};

static void
bind_layer_shell(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	(void) data;
	struct wl_resource *r = wl_resource_create(client, &zwlr_layer_shell_v1_interface, version, id);
	if (r == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &layer_shell_impl, NULL, NULL);
}

// ---------------------------------------------------------------- in-process compositor
//
// Single-threaded on purpose: the compositor is pumped from the poll() wrapper below, on
// wob's own thread. Every time wob is about to wait (its main loop, and libwayland-client's
// roundtrip/dispatch, which call poll() too), the compositor first reads and answers
// everything wob has sent. No second thread, no spinning: this also runs under executors
// that do not preempt threads, and each input always produces the same event sequence.

static struct wl_display *mock_display;
static int server_fd = -1; // compositor end of the socketpair, -1 once the client is gone
static int pumping;
static struct wl_listener client_destroy_listener;

static void
client_gone(struct wl_listener *listener, void *data)
{
	(void) listener, (void) data;
	server_fd = -1;
}

static void
pump_compositor(void)
{
	if (mock_display == NULL || pumping) {
		return;
	}
	pumping = 1;
	struct wl_event_loop *loop = wl_display_get_event_loop(mock_display);
	for (int i = 0; i < 1000 && server_fd >= 0; i++) {
		int unread = 0;
		if (ioctl(server_fd, FIONREAD, &unread) != 0 || unread == 0) {
			break;
		}
		wl_event_loop_dispatch(loop, 0);
		wl_display_flush_clients(mock_display);
	}
	wl_display_flush_clients(mock_display);
	pumping = 0;
}

int
poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
	pump_compositor();
	struct timespec ts, *tsp = NULL;
	if (timeout >= 0) {
		ts.tv_sec = timeout / 1000;
		ts.tv_nsec = (long) (timeout % 1000) * 1000000L;
		tsp = &ts;
	}
	return ppoll(fds, nfds, tsp, NULL);
}

static void
start_compositor(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		perror("wob_headless: socketpair");
		exit(2);
	}

	struct wl_display *display = wl_display_create();
	struct wl_client *client = NULL;
	if (display == NULL || wl_display_init_shm(display) != 0 || wl_global_create(display, &wl_compositor_interface, 4, NULL, bind_compositor) == NULL ||
		wl_global_create(display, &wl_output_interface, 4, NULL, bind_output) == NULL ||
		wl_global_create(display, &zwlr_layer_shell_v1_interface, 1, NULL, bind_layer_shell) == NULL || (client = wl_client_create(display, sv[0])) == NULL) {
		fprintf(stderr, "wob_headless: compositor setup failed\n");
		exit(2);
	}
	client_destroy_listener.notify = client_gone;
	wl_client_add_destroy_listener(client, &client_destroy_listener);

	mock_display = display;
	server_fd = sv[0];
	char fd_str[16];
	snprintf(fd_str, sizeof(fd_str), "%d", sv[1]);
	setenv("WAYLAND_SOCKET", fd_str, 1);
}

// ---------------------------------------------------------------- fixed side inputs

// Returns a path to a regular file holding `content`. An anonymous memfd is used
// (/proc/self/fd/N), so nothing is written to the filesystem; if memfd is unavailable,
// falls back to a private dir under $TMPDIR (default /tmp), removed at exit.
static char tmpdir_path[4096];
static char tmpfile_path[4200];

static void
cleanup_tmp(void)
{
	if (tmpdir_path[0] != '\0') {
		unlink(tmpfile_path);
		rmdir(tmpdir_path);
	}
}

static const char *
write_tmp(const char *name, const char *content)
{
	size_t len = strlen(content);
	int fd = memfd_create(name, 0);
	if (fd >= 0 && write(fd, content, len) == (ssize_t) len) {
		snprintf(tmpfile_path, sizeof(tmpfile_path), "/proc/self/fd/%d", fd);
		if (access(tmpfile_path, R_OK) == 0) {
			return tmpfile_path;
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	const char *base = getenv("TMPDIR");
	if (base == NULL || base[0] == '\0') {
		base = "/tmp";
	}
	snprintf(tmpdir_path, sizeof(tmpdir_path), "%s/wob-headless-XXXXXX", base);
	if (mkdtemp(tmpdir_path) == NULL) {
		perror("wob_headless: mkdtemp");
		exit(2);
	}
	snprintf(tmpfile_path, sizeof(tmpfile_path), "%s/%s", tmpdir_path, name);
	atexit(cleanup_tmp);
	FILE *f = fopen(tmpfile_path, "w");
	if (f == NULL || fputs(content, f) < 0 || fclose(f) != 0) {
		perror("wob_headless: writing temp file");
		exit(2);
	}
	return tmpfile_path;
}

#if defined(WOB_HEADLESS_STDIN)
// Fixed config for the stdin target: two styles, an output section that matches the
// mock output, and non-default colours so the rendered pixels are distinctive.
static const char fixed_config[] = "max = 100\n"
								   "timeout = 1000\n"
								   "width = 200\n"
								   "height = 40\n"
								   "border_offset = 2\n"
								   "border_size = 2\n"
								   "bar_padding = 2\n"
								   "anchor = top left\n"
								   "margin = 5\n"
								   "overflow_mode = wrap\n"
								   "background_color = 101010ff\n"
								   "border_color = c0c0c0ff\n"
								   "bar_color = 20a020ff\n"
								   "\n"
								   "[style.muted]\n"
								   "background_color = 032cfc\n"
								   "bar_color = 7f7f7f\n"
								   "\n"
								   "[style.x]\n"
								   "overflow_bar_color = ff00ff80\n"
								   "\n"
								   "[output.main]\n"
								   "match = HEADLESS-1\n"
								   "width = 300\n"
								   "height = 30\n"
								   "anchor = bottom\n";
#elif defined(WOB_HEADLESS_CONFIG)
// Fixed stdin for the config target: default style, a named style, an overflow.
static const char fixed_stdin[] = "50\n"
								  "25 muted\n"
								  "150\n";
#else
#error "define WOB_HEADLESS_STDIN or WOB_HEADLESS_CONFIG"
#endif

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s [wob options...] <input>\n", argv[0]);
		return 2;
	}
	const char *input = argv[argc - 1];
	trace = getenv("WOB_MOCK_TRACE") != NULL;

	// wob's seccomp sandbox would kill the sanitizer runtime; wob documents this switch.
	setenv("WOB_DISABLE_PLEDGE", "1", 1);

	char **wob_argv = calloc((size_t) argc + 3, sizeof(char *));
	int n = 0;
	wob_argv[n++] = "wob";
	for (int i = 1; i < argc - 1; i++) {
		wob_argv[n++] = argv[i];
	}

#if defined(WOB_HEADLESS_STDIN)
	const char *config_path = write_tmp("wob.ini", fixed_config);
	const char *stdin_path = input;
#else
	const char *config_path = input;
	const char *stdin_path = write_tmp("stdin", fixed_stdin);
#endif
	wob_argv[n++] = "-c";
	wob_argv[n++] = (char *) config_path;
	wob_argv[n] = NULL;

	// a regular file on stdin: every line is processed until EOF (a pipe would hang up
	// after the first read)
	if (freopen(stdin_path, "r", stdin) == NULL) {
		fprintf(stderr, "wob_headless: cannot open %s: %s\n", stdin_path, strerror(errno));
		return 2;
	}

	start_compositor();
	return wob_main(n, wob_argv);
}
