#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ext-data-control-v1-client-protocol.h"
#include "fdio_full.h"
#include "ssb.h"
#include "uSynergy.h"

#define CLIPBOARD_LIMIT (USYNERGY_CLIPBOARD_MAX_SIZE - USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE)

static bool submit(const struct sockaddr_un *address, char selection, const struct ssb *input)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	bool result = !connect(fd, (const struct sockaddr *)address, sizeof(*address)) &&
		write_full(fd, &selection, 1, 0) &&
		write_full(fd, &input->pos, sizeof(input->pos), 0) &&
		(!input->pos || write_full(fd, input->buf, input->pos, 0));
	close(fd);
	return result;
}

static bool append(struct ssb *input, const char *data, size_t size)
{
	if (size > CLIPBOARD_LIMIT - input->pos ||
	    (size > input->size - input->pos && !ssb_grow_min(input, size)))
		return false;
	memcpy(input->buf + input->pos, data, size);
	input->pos += size;
	return true;
}

static bool forward_stdin(const struct sockaddr_un *address, char selection)
{
	const char *state = getenv("CLIPBOARD_STATE");
	if (state && strcmp(state, "data"))
		return true;

	struct ssb input = {0};
	char chunk[8192];
	size_t count;
	bool ok = true;
	while (ok && (count = fread(chunk, 1, sizeof(chunk), stdin)))
		ok = append(&input, chunk, count);
	ok = ok && !ferror(stdin) && submit(address, selection, &input);
	ssb_free(&input);
	return ok;
}

struct watcher {
	const struct sockaddr_un *address;
	char selection;
	struct wl_seat *seat;
	struct ext_data_control_manager_v1 *manager;
	struct ext_data_control_offer_v1 *current;
	struct ssb input;
	int transfer;
	bool finished;
};

struct offer_types {
	char *mime;
	int rank;
	bool sensitive;
};

static void offered_type(void *data, struct ext_data_control_offer_v1 *offer, const char *mime)
{
	struct offer_types *types = data;
	if (!strcmp(mime, "x-kde-passwordManagerHint")) {
		types->sensitive = true;
		return;
	}

	int rank = 0;
	if (!strcmp(mime, "image/png"))
		rank = 4;
	else if (!strcmp(mime, "text/plain;charset=utf-8") || !strcmp(mime, "UTF8_STRING"))
		rank = 3;
	else if (!strcmp(mime, "text/plain"))
		rank = 2;
	else if (!strncmp(mime, "text/", 5) || !strcmp(mime, "TEXT") || !strcmp(mime, "STRING"))
		rank = 1;
	if (rank > types->rank) {
		char *copy = strdup(mime);
		if (!copy)
			return;
		free(types->mime);
		types->mime = copy;
		types->rank = rank;
	}
}

static void destroy_offer(struct ext_data_control_offer_v1 *offer)
{
	if (!offer)
		return;
	struct offer_types *types = ext_data_control_offer_v1_get_user_data(offer);
	if (types) {
		free(types->mime);
		free(types);
	}
	ext_data_control_offer_v1_destroy(offer);
}

static void new_offer(void *data, struct ext_data_control_device_v1 *device,
		struct ext_data_control_offer_v1 *offer)
{
	static const struct ext_data_control_offer_v1_listener listener = { .offer = offered_type };
	struct offer_types *types = calloc(1, sizeof(*types));
	if (types)
		ext_data_control_offer_v1_add_listener(offer, &listener, types);
}

static void close_transfer(struct watcher *watch)
{
	if (watch->transfer >= 0)
		close(watch->transfer);
	watch->transfer = -1;
	watch->input.pos = 0;
}

static void accept_offer(struct watcher *watch, struct ext_data_control_offer_v1 *offer, char selection)
{
	if (selection != watch->selection) {
		destroy_offer(offer);
		return;
	}
	close_transfer(watch);
	destroy_offer(watch->current);
	watch->current = offer;
	if (!offer)
		return;

	struct offer_types *types = ext_data_control_offer_v1_get_user_data(offer);
	if (!types || types->sensitive || !types->mime)
		return;

	int pipe_fds[2];
	if (pipe2(pipe_fds, O_CLOEXEC) < 0)
		return;
	if (!fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK)) {
		ext_data_control_offer_v1_receive(offer, types->mime, pipe_fds[1]);
		watch->transfer = pipe_fds[0];
	} else {
		close(pipe_fds[0]);
	}
	close(pipe_fds[1]);
}

static void clipboard(void *data, struct ext_data_control_device_v1 *device,
		struct ext_data_control_offer_v1 *offer)
{
	accept_offer(data, offer, 'c');
}

static void primary(void *data, struct ext_data_control_device_v1 *device,
		struct ext_data_control_offer_v1 *offer)
{
	accept_offer(data, offer, 'p');
}

static void finished(void *data, struct ext_data_control_device_v1 *device)
{
	struct watcher *watch = data;
	watch->finished = true;
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version)
{
	struct watcher *watch = data;
	if (!watch->seat && !strcmp(interface, wl_seat_interface.name))
		watch->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
	else if (!watch->manager && !strcmp(interface, ext_data_control_manager_v1_interface.name))
		watch->manager = wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static void read_transfer(struct watcher *watch)
{
	char chunk[8192];
	ssize_t count = read(watch->transfer, chunk, sizeof(chunk));
	if (count > 0 && append(&watch->input, chunk, count))
		return;
	if (count < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (!count) {
		/* EOF from an abandoned PNG request is not a text clipboard update. */
		struct offer_types *types = ext_data_control_offer_v1_get_user_data(watch->current);
		if (watch->input.pos || types->rank != 4)
			submit(watch->address, watch->selection, &watch->input);
	}
	close_transfer(watch);
}

static bool watch_selection(const struct sockaddr_un *address, char selection)
{
	struct wl_display *display = wl_display_connect(NULL);
	if (!display)
		return false;
	struct watcher watch = { .address = address, .selection = selection, .transfer = -1 };
	static const struct wl_registry_listener registry_listener = { global, global_remove };
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, &watch);
	if (wl_display_roundtrip(display) < 0 || !watch.manager || !watch.seat) {
		wl_display_disconnect(display);
		return false;
	}

	struct ext_data_control_device_v1 *device = ext_data_control_manager_v1_get_data_device(watch.manager, watch.seat);
	static const struct ext_data_control_device_v1_listener device_listener = {
		.data_offer = new_offer,
		.selection = clipboard,
		.finished = finished,
		.primary_selection = primary,
	};
	ext_data_control_device_v1_add_listener(device, &device_listener, &watch);
	while (!watch.finished) {
		if (wl_display_dispatch_pending(display) < 0 || watch.finished)
			break;
		struct pollfd fds[] = {
			{ .fd = wl_display_get_fd(display), .events = POLLIN },
			{ .fd = watch.transfer, .events = POLLIN },
		};
		if (wl_display_flush(display) < 0) {
			if (errno != EAGAIN)
				break;
			fds[0].events |= POLLOUT;
		}
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(display) < 0)
			break;
		if (!watch.finished && watch.transfer >= 0 && watch.transfer == fds[1].fd && fds[1].revents)
			read_transfer(&watch);
	}

	close_transfer(&watch);
	ssb_free(&watch.input);
	destroy_offer(watch.current);
	ext_data_control_device_v1_destroy(device);
	ext_data_control_manager_v1_destroy(watch.manager);
	wl_seat_destroy(watch.seat);
	wl_registry_destroy(registry);
	wl_display_disconnect(display);
	return true;
}

int main(int argc, char **argv)
{
	bool watch = argc == 4 && !strcmp(argv[1], "--watch");
	if (argc != 3 && !watch)
		return EXIT_FAILURE;
	char *selection = argv[watch ? 2 : 1];
	char *path = argv[watch ? 3 : 2];
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	if ((strcmp(selection, "c") && strcmp(selection, "p")) || strlen(path) >= sizeof(address.sun_path))
		return EXIT_FAILURE;
	strcpy(address.sun_path, path);

	if (!watch)
		return forward_stdin(&address, *selection) ? EXIT_SUCCESS : EXIT_FAILURE;

	signal(SIGPIPE, SIG_IGN);
	if (watch_selection(&address, *selection))
		return EXIT_SUCCESS;

	/* Older compositors can still use wl-paste's legacy data-control path. */
	int output = open("/dev/null", O_WRONLY);
	if (output >= 0 && output != STDOUT_FILENO) {
		dup2(output, STDOUT_FILENO);
		close(output);
	}
	char *fallback[] = { "wl-paste", "--no-newline", "--watch", argv[0], selection, path, NULL };
	char *fallback_primary[] = { "wl-paste", "--primary", "--no-newline", "--watch",
		argv[0], selection, path, NULL };
	signal(SIGPIPE, SIG_DFL);
	execvp("wl-paste", *selection == 'c' ? fallback : fallback_primary);
	return EXIT_FAILURE;
}
