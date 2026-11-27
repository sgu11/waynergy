#include "clip.h"
#include "clip-image.h"
#include "wayland.h"
#include "net.h"

extern uSynergyContext synContext;
extern char **environ;

int clipMonitorFd = -1;
struct sockaddr_un clipMonitorAddr;
pid_t clipMonitorPid[2];

/* A published PNG may originate from an equivalent but byte-different DIB.
 * Compare the exact Wayland representation to suppress that watcher echo. */
static struct {
	unsigned char *data;
	size_t size;
} published_image[2];

static void clipLocalUpdate(enum uSynergyClipboardId id, const unsigned char *data, size_t size)
{
	if (published_image[id].data && published_image[id].size == size &&
	    !memcmp(published_image[id].data, data, size))
		return;

	free(published_image[id].data);
	published_image[id].data = NULL;
	if (clipIsPng(data, size)) {
		size_t dib_size;
		unsigned char *dib = clipPngToDib(data, size, &dib_size);
		if (dib) {
			uSynergyUpdateClipData(&synContext, id, USYNERGY_CLIPBOARD_FORMAT_BITMAP, dib_size, dib);
			free(dib);
		}
	} else if (!memchr(data, '\0', size)) {
		uSynergyUpdateClipBuf(&synContext, id, size, (const char *)data);
	}
}

/* check for wl-clipboard's presence */
bool clipHaveWlClipboard(void)
{
	bool ret = true;
	pid_t pid;
	int status;
	char *argv_0[] = {
		"wl-paste",
		"-v",
		NULL
	};
	char *argv_1[] = {
		"wl-copy",
		"-v",
		NULL
	};
	char **argv[] = {argv_0, argv_1};

	sigWaitSIGCHLD(true);

	for (int i = 0; i < 2; ++i) {
		if (posix_spawnp(&pid, argv[i][0], NULL, NULL, argv[i], environ)) {
			ret = false;
			goto done;
		}
		if (waitpid(pid, &status, 0) != pid) {
			ret = false;
			goto done;
		}
		if (status) {
			ret = false;
			goto done;
		}
		logDbg("Found %s", argv[i][0]);
	}
done:
	sigWaitSIGCHLD(false);
	return ret;
}

/* set up sockets */
bool clipSetupSockets()
{
	char *path;

	path = osGetRuntimePath("waynergy-clip-sock");
	strncpy(clipMonitorAddr.sun_path, path, sizeof(clipMonitorAddr.sun_path) - 1);
	free(path);
	unlink(clipMonitorAddr.sun_path);
	clipMonitorAddr.sun_family = AF_UNIX;
	if ((clipMonitorFd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1) {
		logPErr("socket");
		return false;
	}
	if (bind(clipMonitorFd, (struct sockaddr *)&clipMonitorAddr, sizeof(clipMonitorAddr)) == -1) {
		logPErr("bind");
		return false;
	}
	if (listen(clipMonitorFd, 8) == -1) {
		logPErr("listen");
		return false;
	}
	for (int i = POLLFD_CLIP_UPDATER; i < POLLFD_COUNT; ++i) {
		netPollFd[i].fd = -1;
	}
	return true;
}

/* spawn wl-paste watchers */
bool clipSpawnMonitors(void)
{
	char *argv_0[] = {
			"wl-paste",
			"-n",
			"-w",
			"waynergy-clip-update",
			"c",
			clipMonitorAddr.sun_path,
			NULL
	};
	char *argv_1[] = {
			"wl-paste",
			"-n",
			"--primary",
			"-w",
			"waynergy-clip-update",
			"p",
			clipMonitorAddr.sun_path,
			NULL
	};
	char **argv[] = { argv_0, argv_1 };
	/* wl-paste infers the requested MIME type from stdout's filename.
	 * Watch helpers use the socket, so logs must not influence selection. */
	posix_spawn_file_actions_t actions;
	int error = posix_spawn_file_actions_init(&actions);
	if (error) {
		errno = error;
		logPErr("clipboard watcher file actions");
		return false;
	}
	error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
	for (int i = 0; !error && i < 2; ++i)
		error = posix_spawnp(clipMonitorPid + i, "wl-paste", &actions, NULL, argv[i], environ);
	posix_spawn_file_actions_destroy(&actions);
	if (error) {
		errno = error;
		logPErr("clipboard watcher spawn");
		return false;
	}
	return true;
}

/* process poll data */
void clipMonitorPollProc(struct pollfd *pfd)
{
	size_t len;
	char c_id;
	unsigned char *buf = NULL;
	enum uSynergyClipboardId id;
	if (pfd->revents & POLLIN) {
		if (pfd->fd == clipMonitorFd) {
			for (int i = POLLFD_CLIP_UPDATER; i < POLLFD_COUNT; ++i) {
				if (netPollFd[i].fd == -1) {
					logDbg("Accepting");
					netPollFd[i].fd = accept4(clipMonitorFd, NULL, NULL, SOCK_CLOEXEC);
					if (netPollFd[i].fd == -1) {
						logPErr("accept");
						switch (errno) {
							case ECONNABORTED:
							case EINTR:
								break;
							default:
								logErr("clipboard update socket is broken");
								close(clipMonitorFd);
								clipMonitorFd = -1;
								netPollFd[POLLFD_CLIP_MON].fd = -1;
								break;
						}
					}
					return;
				}
			}
			logErr("No free updater file descriptors -- doing nothing");
		} else {
			if (!read_full(pfd->fd, &c_id, 1, 0)) {
				logPErr("Could not read clipboard ID");
				goto done;
			}
			if (!read_full(pfd->fd, &len, sizeof(len), 0)) {
				logPErr("Could not read clipboard data length");
				goto done;
			}
			if (len > USYNERGY_CLIPBOARD_MAX_SIZE - USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE)
				goto done;
			buf = malloc(len ? len : 1);
			if (!buf)
				goto done;
			if (!read_full(pfd->fd, buf, len, 0)) {
				logPErr("Could not read clipboard data");
				goto done;
			}
			if (c_id == 'p') {
				id = SYNERGY_CLIPBOARD_SELECTION;
			} else if (c_id == 'c') {
				id = SYNERGY_CLIPBOARD_CLIPBOARD;
			} else {
				logErr("Unknown clipboard ID %c", c_id);
				goto done;
			}
			logDbg("Clipboard data read for %c: %zu bytes", c_id, len);
			clipLocalUpdate(id, buf, len);
done:
			shutdown(pfd->fd, SHUT_RDWR);
			close(pfd->fd);
			pfd->fd = -1;
			free(buf);
		}
	} else if (pfd->fd >= 0 && pfd->fd != clipMonitorFd &&
	           (pfd->revents & (POLLHUP | POLLERR | POLLNVAL))) {
		close(pfd->fd);
		pfd->fd = -1;
	}
	return;
}


/* set wayland clipboard with wl-copy */
bool clipWlCopy(enum uSynergyClipboardId id, enum uSynergyClipboardFormat format,
		const unsigned char *data, size_t len)
{
	unsigned char *png = NULL;
	char *mime = "text/plain;charset=utf-8";
	if (format != USYNERGY_CLIPBOARD_FORMAT_TEXT) {
		png = clipDibToPng(data, len, &len);
		if (!png)
			return false;
		data = png;
		mime = "image/png";
	}

	char *argv[] = { "wl-copy", "-f", "--type", mime,
		id == SYNERGY_CLIPBOARD_SELECTION ? "--primary" : NULL, NULL };
	pid_t pid;
	posix_spawn_file_actions_t actions;
	int fd[2];
	bool result = false;
	if (pipe2(fd, O_CLOEXEC) == -1) {
		logPErr("clipboard pipe");
		goto done;
	}
	int error = posix_spawn_file_actions_init(&actions);
	if (!error) {
		error = posix_spawn_file_actions_adddup2(&actions, fd[0], STDIN_FILENO);
		if (!error)
			error = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
		posix_spawn_file_actions_destroy(&actions);
	}
	close(fd[0]);
	if (!error) {
		result = write_full(fd[1], data, len, 0);
	} else {
		errno = error;
		logPErr("wl-copy spawn");
	}
	close(fd[1]);

done:
	if (result) {
		free(published_image[id].data);
		published_image[id].data = png;
		published_image[id].size = png ? len : 0;
	} else {
		free(png);
	}
	return result;
}
