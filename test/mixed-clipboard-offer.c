#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ext-data-control-v1-client-protocol.h"
#include "fdio_full.h"

struct provider {
	struct ext_data_control_manager_v1 *manager;
	struct wl_seat *seat;
	const char *path;
	bool done;
};

static void global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version)
{
	struct provider *provider = data;
	if (!strcmp(interface, wl_seat_interface.name))
		provider->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
	else if (!strcmp(interface, ext_data_control_manager_v1_interface.name))
		provider->manager = wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1);
}

static void remove_global(void *data, struct wl_registry *registry, uint32_t name)
{
}

static void send(void *data, struct ext_data_control_source_v1 *source, const char *mime, int fd)
{
	struct provider *provider = data;
	if (!strcmp(mime, "image/png")) {
		FILE *png = fopen(provider->path, "rb");
		if (png) {
			char buffer[8192];
			size_t count;
			while ((count = fread(buffer, 1, sizeof(buffer), png)) && write_full(fd, buffer, count, 0))
				;
			fclose(png);
		}
	} else {
		const char *text = !strcmp(mime, "text/html")
			? "<img src='clipboard'>" : "https://example.invalid/clipboard";
		write_full(fd, text, strlen(text), 0);
	}
	close(fd);
}

static void cancelled(void *data, struct ext_data_control_source_v1 *source)
{
	struct provider *provider = data;
	provider->done = true;
}

int main(int argc, char **argv)
{
	const bool plain = argc == 3 && !strcmp(argv[2], "--plain");
	if (argc != 2 && !plain)
		return EXIT_FAILURE;
	struct wl_display *display = wl_display_connect(NULL);
	if (!display)
		return EXIT_FAILURE;
	struct provider provider = { .path = argv[1] };
	struct wl_registry *registry = wl_display_get_registry(display);
	static const struct wl_registry_listener globals = { global, remove_global };
	wl_registry_add_listener(registry, &globals, &provider);
	if (wl_display_roundtrip(display) < 0 || !provider.manager || !provider.seat)
		return EXIT_FAILURE;

	struct ext_data_control_device_v1 *device =
		ext_data_control_manager_v1_get_data_device(provider.manager, provider.seat);
	struct ext_data_control_source_v1 *source = ext_data_control_manager_v1_create_data_source(provider.manager);
	static const struct ext_data_control_source_v1_listener listener = { send, cancelled };
	ext_data_control_source_v1_add_listener(source, &listener, &provider);
	if (plain)
		ext_data_control_source_v1_offer(source, "text/plain;charset=utf-8");
	ext_data_control_source_v1_offer(source, "text/x-moz-url");
	ext_data_control_source_v1_offer(source, "text/html");
	ext_data_control_source_v1_offer(source, "image/png");
	ext_data_control_device_v1_set_selection(device, source);
	while (!provider.done && wl_display_dispatch(display) >= 0)
		;
	wl_display_disconnect(display);
	return EXIT_SUCCESS;
}
