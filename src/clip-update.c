#include <sys/socket.h>
#include <sys/un.h>
#include "ssb.h"
#include "fdio_full.h"
#include "uSynergy.h"

int main(int argc, char **argv)
{
	if (argc != 3)
		return EXIT_FAILURE;

	const char *state = getenv("CLIPBOARD_STATE");
	if (state && strcmp(state, "data"))
		return EXIT_SUCCESS;

	struct sockaddr_un address = { .sun_family = AF_UNIX };
	if (strlen(argv[2]) >= sizeof(address.sun_path))
		return EXIT_FAILURE;
	strcpy(address.sun_path, argv[2]);

	const size_t limit = USYNERGY_CLIPBOARD_MAX_SIZE - USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE;
	struct ssb input = {0};
	int result = EXIT_FAILURE;
	char chunk[8192];
	size_t count;
	while ((count = fread(chunk, 1, sizeof(chunk), stdin))) {
		if (count > limit - input.pos)
			goto done;
		if (count > input.size - input.pos && !ssb_grow_min(&input, count))
			goto done;
		memcpy(input.buf + input.pos, chunk, count);
		input.pos += count;
	}
	if (ferror(stdin))
		goto done;

	int sock = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sock == -1)
		goto done;
	if (!connect(sock, (struct sockaddr *)&address, sizeof(address)) &&
	    write_full(sock, argv[1], 1, 0) &&
	    write_full(sock, &input.pos, sizeof(input.pos), 0) &&
	    (!input.pos || write_full(sock, input.buf, input.pos, 0)))
		result = EXIT_SUCCESS;
	close(sock);

done:
	ssb_free(&input);
	return result;
}
