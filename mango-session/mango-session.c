/* mango-session: remembers the open windows and puts them back after a restart.
 *
 * A separate program on purpose: it only talks to mango's IPC socket, so a bug
 * here can lose a session but cannot take the desktop down.
 *
 * Nothing read from the state file, from /proc or from a window reaches a shell
 * or mango's config parser as text. Commands are looked up again when restoring
 * and command lines are never saved, because they can hold passwords. */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_WIN 256
#define MAX_MON 16
#define MAX_TAG 32
#define MAX_CONF 64
#define POLL_MS 3000
/* A closed window is only forgotten after this long. When the machine shuts
 * down the windows go first, and that must not be saved as "no windows". */
#define CLOSE_DELAY_MS 12000

typedef struct {
	int id, pid;
	char appid[256], title[512], monitor[64];
	unsigned tags;
	int x, y, w, h;
	bool floating, fullscreen, maximized, minimized, global, overlay, fakefs;
	bool group, group_shown, swallowed, focused;
	bool vague; /* the rectangle is not the one it has when tiled */
	/* mango only calculates positions on a tag that is shown. Until then the
	 * saved one counts, and this is what mango reports instead. */
	bool unseen;
	int fake[4];
	double prop;
	int group_of;  /* index of the visible member, -1 when not a hidden one */
	unsigned rank; /* higher = focused more recently */
	char kind;	   /* 't' terminal, 'a' application, 0 cannot be reopened */
	char cwd[PATH_MAX], claude[40], program[64];
	char opts[1024]; /* options of Claude Code, one per line */
	int cur;		 /* id of the window that now stands in for this one */
	pid_t child;
	long started;
	bool held; /* waits for an application before it is opened */
	char token[48];
} Win;

typedef struct {
	char name[64];
	int x, y, w, h;
	unsigned active;
	bool focused;
	char layout[MAX_TAG + 1][24];
} Mon;

typedef struct {
	Win win[MAX_WIN];
	int nwin;
	Mon mon[MAX_MON];
	int nmon;
	char instance[256];
} State;

static struct {
	char ignore[MAX_CONF][256];
	int nignore;
	char program[MAX_CONF][64];
	int nprogram;
	char app[MAX_CONF][256], command[MAX_CONF][1024];
	int ncommand;
} conf;

static const char *sock_path;
static int mango_fd = -1;
static mode_t user_umask;
static unsigned rank_counter;
static bool debug;

static void say(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fputs("mango-session: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static long now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void sleep_ms(long ms) {
	struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&t, NULL);
}

/* Waits, but not longer than mango lives. */
static bool mango_gone(long ms) {
	struct pollfd p = {.fd = mango_fd, .events = POLLIN};
	return poll(&p, 1, (int)ms) > 0;
}

/* false when it did not fit */
static bool copy(char *dst, size_t size, const char *src) {
	int n = snprintf(dst, size, "%s", src ? src : "");
	return n >= 0 && (size_t)n < size;
}

/* ---------- mango IPC ---------- */

static char *ipc_raw(const char *cmd) {
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	struct timeval timeout = {.tv_sec = 3};
	if (!copy(addr.sun_path, sizeof(addr.sun_path), sock_path))
		return NULL;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return NULL;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

	size_t len = strlen(cmd), cap = 65536, used = 0;
	char *buf = NULL;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
		send(fd, cmd, len, MSG_NOSIGNAL) != (ssize_t)len ||
		!(buf = malloc(cap)))
		goto fail;
	while (1) {
		if (used + 1 >= cap) {
			char *bigger = cap < (16u << 20) ? realloc(buf, cap * 2) : NULL;
			if (!bigger)
				goto fail;
			buf = bigger;
			cap *= 2;
		}
		ssize_t n = recv(fd, buf + used, cap - used - 1, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			goto fail;
		used += (size_t)n;
		if (n == 0 || buf[used - 1] == '\n')
			break;
	}
	if (used == 0)
		goto fail;
	buf[used] = '\0';
	close(fd);
	return buf;
fail:
	free(buf);
	close(fd);
	return NULL;
}

static cJSON *ipc_get(const char *what) {
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "get %s\n", what);
	char *raw = ipc_raw(cmd);
	cJSON *json = raw ? cJSON_Parse(raw) : NULL;
	free(raw);
	return json;
}

static bool dispatch(const char *fmt, ...) {
	char cmd[PATH_MAX + 128] = "dispatch ";
	size_t used = strlen(cmd);
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(cmd + used, sizeof(cmd) - used - 1, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof(cmd) - used - 1 || strchr(cmd, '\n'))
		return false;
	if (debug)
		say("%ld ms: %s", now_ms() % 100000, cmd);
	strcat(cmd, "\n");
	char *raw = ipc_raw(cmd);
	bool ok = raw && strstr(raw, "\"success\"");
	free(raw);
	return ok;
}

/* ---------- JSON helpers ---------- */

static int to_int(const cJSON *v, int fallback) {
	if (!cJSON_IsNumber(v) || !(v->valuedouble > -1e9 && v->valuedouble < 1e9))
		return fallback;
	return (int)v->valuedouble;
}

static int num(const cJSON *o, const char *key, int fallback) {
	return to_int(cJSON_GetObjectItemCaseSensitive(o, key), fallback);
}

static bool flag(const cJSON *o, const char *key) {
	return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, key));
}

static void str(const cJSON *o, const char *key, char *dst, size_t size) {
	const char *s =
		cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, key));
	/* a value that does not fit is dropped, half a path is worse than none */
	if (!copy(dst, size, s))
		dst[0] = '\0';
}

static unsigned tag_mask(const cJSON *list) {
	unsigned mask = 0;
	const cJSON *t;
	cJSON_ArrayForEach(t, list) {
		if (cJSON_IsNumber(t) && t->valuedouble >= 1 &&
			t->valuedouble <= MAX_TAG)
			mask |= 1u << ((int)t->valuedouble - 1);
	}
	return mask;
}

static cJSON *tag_list(unsigned mask) {
	cJSON *list = cJSON_CreateArray();
	for (int t = 1; t <= MAX_TAG; t++)
		if (mask & (1u << (t - 1)))
			cJSON_AddItemToArray(list, cJSON_CreateNumber(t));
	return list;
}

static int first_tag(unsigned mask) {
	return mask ? __builtin_ctz(mask) + 1 : 0;
}

static const char *tag_text(unsigned mask, char *buf, size_t size) {
	size_t used = 0;
	buf[0] = '\0';
	for (int t = 1; t <= MAX_TAG && used + 5 < size; t++)
		if (mask & (1u << (t - 1)))
			used += (size_t)snprintf(buf + used, size - used, "%s%d",
									 used ? "|" : "", t);
	return buf;
}

static void win_common(const cJSON *o, Win *w) {
	w->id = num(o, "id", 0);
	w->pid = num(o, "pid", 0);
	str(o, "appid", w->appid, sizeof(w->appid));
	str(o, "title", w->title, sizeof(w->title));
	str(o, "monitor", w->monitor, sizeof(w->monitor));
	w->tags = tag_mask(cJSON_GetObjectItemCaseSensitive(o, "tags"));
	w->x = num(o, "x", 0);
	w->y = num(o, "y", 0);
	w->w = num(o, "width", 0);
	w->h = num(o, "height", 0);
	w->floating = flag(o, "is_floating");
	w->fullscreen = flag(o, "is_fullscreen");
	w->maximized = flag(o, "is_maximized");
	w->minimized = flag(o, "is_minimized");
	w->global = flag(o, "is_global");
	w->overlay = flag(o, "is_overlay");
	w->fakefs = flag(o, "is_fakefullscreen");
	w->group = flag(o, "is_group");
	w->group_shown = flag(o, "is_group_focus");
	w->focused = flag(o, "is_focused");
	w->vague = flag(o, "vague");
	const cJSON *p = cJSON_GetObjectItemCaseSensitive(o, "scroller_proportion");
	w->prop = cJSON_IsNumber(p) && p->valuedouble > 0 && p->valuedouble <= 1
				  ? p->valuedouble
				  : 0;
	w->group_of = -1;
}

/* ---------- reading the running compositor ---------- */

static bool read_windows(State *s) {
	cJSON *json = ipc_get("all-clients");
	const cJSON *list = cJSON_GetObjectItemCaseSensitive(json, "clients"), *o;
	bool ok = cJSON_IsArray(list);
	int shown = -1;
	s->nwin = 0;
	cJSON_ArrayForEach(o, list) {
		if (s->nwin == MAX_WIN)
			break;
		Win *w = &s->win[s->nwin];
		memset(w, 0, sizeof(*w));
		win_common(o, w);
		w->swallowed = flag(o, "is_swallowedby");
		if (flag(o, "is_namedscratchpad"))
			w->swallowed = true; /* its own key opens it again */
		/* mango lists the hidden members right after the visible one */
		if (w->group && w->group_shown)
			shown = s->nwin;
		else if (w->group)
			w->group_of = shown;
		s->nwin++;
	}
	cJSON_Delete(json);
	return ok;
}

static bool read_monitors(State *s, bool layouts_too) {
	cJSON *json = ipc_get("all-monitors");
	cJSON *tags = layouts_too ? ipc_get("all-tags") : NULL;
	static cJSON *layouts; /* these never change, so ask only once */
	const cJSON *o, *e, *t, *l;
	if (layouts_too && !cJSON_GetObjectItemCaseSensitive(layouts, "layouts")) {
		cJSON_Delete(layouts);
		layouts = ipc_get("layouts");
	}
	s->nmon = 0;
	cJSON_ArrayForEach(o, cJSON_GetObjectItemCaseSensitive(json, "monitors")) {
		if (s->nmon == MAX_MON)
			break;
		Mon *m = &s->mon[s->nmon++];
		memset(m, 0, sizeof(*m));
		str(o, "name", m->name, sizeof(m->name));
		m->x = num(o, "x", 0);
		m->y = num(o, "y", 0);
		m->w = num(o, "width", 0);
		m->h = num(o, "height", 0);
		m->focused = flag(o, "active");
		m->active =
			tag_mask(cJSON_GetObjectItemCaseSensitive(o, "active_tags"));
		cJSON_ArrayForEach(e,
						   cJSON_GetObjectItemCaseSensitive(tags, "all_tags")) {
			char name[64], symbol[24], other[24];
			str(e, "monitor", name, sizeof(name));
			if (strcmp(name, m->name))
				continue;
			cJSON_ArrayForEach(t, cJSON_GetObjectItemCaseSensitive(e, "tags")) {
				int i = num(t, "index", 0);
				if (i < 1 || i > MAX_TAG)
					continue;
				str(t, "layout", symbol, sizeof(symbol));
				cJSON_ArrayForEach(
					l, cJSON_GetObjectItemCaseSensitive(layouts, "layouts")) {
					str(l, "symbol", other, sizeof(other));
					if (!strcmp(symbol, other))
						str(l, "name", m->layout[i], sizeof(m->layout[i]));
				}
			}
		}
	}
	cJSON_Delete(json);
	cJSON_Delete(tags);
	return s->nmon > 0;
}

/* ---------- /proc ---------- */

static ssize_t read_bytes(const char *path, char *buf, size_t size) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, size - 1);
	close(fd);
	buf[n > 0 ? n : 0] = '\0';
	return n;
}

static bool read_file(const char *path, char *buf, size_t size) {
	return read_bytes(path, buf, size) >= 0;
}

static void proc_name(int pid, char *buf, size_t size) {
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	if (!read_file(path, buf, size))
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	/* NixOS runs "btop" as ".btop-wrapped" */
	char *wrapped = buf[0] == '.' ? strstr(buf, "-wrap") : NULL;
	if (wrapped) {
		*wrapped = '\0';
		memmove(buf, buf + 1, strlen(buf));
	}
}

static int proc_child(int pid) {
	char path[64], buf[256];
	snprintf(path, sizeof(path), "/proc/%d/task/%d/children", pid, pid);
	return read_file(path, buf, sizeof(buf)) ? atoi(buf) : 0;
}

/* Field of /proc/pid/stat, counted from 3 (state). The name before it can hold
 * spaces and brackets, so start after the last one. */
static long long proc_stat(int pid, int field) {
	char path[64], buf[1024];
	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	if (!read_file(path, buf, sizeof(buf)))
		return 0;
	char *p = strrchr(buf, ')');
	for (int i = 2; p && i < field; i++)
		p = strchr(p + 1, ' ');
	return p ? atoll(p + 1) : 0;
}

static bool in_list(const char *s, const char *const *list) {
	for (; *list; list++)
		if (!strcmp(s, *list))
			return true;
	return false;
}

static bool is_uuid(const char *s) {
	for (int i = 0; i < 36; i++)
		if (i == 8 || i == 13 || i == 18 || i == 23
				? s[i] != '-'
				: !isxdigit((unsigned char)s[i]))
			return false;
	return s[36] == '\0';
}

static const char *home(void) {
	const char *h = getenv("HOME");
	return h && h[0] == '/' ? h : "/";
}

/* Options worth keeping for a resumed conversation. Without the restricting
 * ones it could do more than before. A prompt is never repeated, and what can
 * hold secrets (settings as text, system prompts) is not saved. The options are
 * kept as lines; anything unknown is skipped. */
static void claude_options(const char *const *arg, int n, char *dst,
						   size_t size) {
	static const char *const plain[] = {"--dangerously-skip-permissions",
										"--allow-dangerously-skip-permissions",
										"--restricted",
										"--safe-mode",
										"--bare",
										"--strict-mcp-config",
										"--disable-slash-commands",
										"--ax-screen-reader",
										"--chrome",
										"--no-chrome",
										"--ide",
										"--brief",
										"--verbose",
										NULL};
	static const char *const single[] = {
		"--model",			 "--fallback-model",
		"--effort",			 "--permission-mode",
		"--agent",			 "--autocompact",
		"--setting-sources", "--settings",
		"--plugin-dir",		 NULL};
	static const char *const many[] = {
		"--allowedTools",	 "--allowed-tools",
		"--disallowedTools", "--disallowed-tools",
		"--tools",			 "--add-dir",
		"--mcp-config",		 NULL};
	size_t used = 0;
	dst[0] = '\0';
	for (int i = 0; i < n;) {
		char name[64];
		if (!strcmp(arg[i], "--"))
			break; /* only the prompt follows */
		const char *equal = strchr(arg[i], '=');
		int len = equal ? (int)(equal - arg[i]) : (int)strlen(arg[i]);
		int first = i, max = 0;
		if (len < (int)sizeof(name))
			snprintf(name, sizeof(name), "%.*s", len, arg[i]);
		else
			name[0] = '\0';
		if (in_list(name, single))
			max = 1;
		else if (in_list(name, many))
			max = n;
		else if (equal || !in_list(name, plain))
			name[0] = '\0';
		bool ok = name[0] && !strchr(arg[i], '\n') &&
				  !(equal && strchr("{[", equal[1]));
		i++;
		if (equal && max == 1)
			max = 0;
		for (int k = 0; k < max && i < n && arg[i][0] != '-'; k++, i++)
			ok = ok && arg[i][0] != '{' && arg[i][0] != '[' &&
				 !strchr(arg[i], '\n');
		for (int k = first; ok && k < i; k++) {
			int got = snprintf(dst + used, size - used, "%s%s",
							   used ? "\n" : "", arg[k]);
			if (got < 0 || (size_t)got >= size - used) {
				dst[0] = '\0'; /* all or none */
				return;
			}
			used += (size_t)got;
		}
	}
}

static int split_lines(char *text, const char **part, int max) {
	int n = 0;
	for (char *p; *text && n < max && (p = strsep(&text, "\n"));) {
		part[n++] = p;
		if (!text)
			break;
	}
	return n;
}

/* Claude Code keeps one small file per running process with its conversation
 * and the folder this was started in, the only one it can be resumed from. */
static bool claude_id(int pid, Win *w) {
	char path[PATH_MAX], buf[8192], id[64], started[32], dir[PATH_MAX];
	const char *arg[128];
	int n = 0;
	if (pid <= 1)
		return false;
	snprintf(path, sizeof(path), "%s/.claude/sessions/%d.json", home(), pid);
	if (!read_file(path, buf, sizeof(buf)))
		return false;
	cJSON *json = cJSON_Parse(buf);
	str(json, "sessionId", id, sizeof(id));
	str(json, "procStart", started, sizeof(started));
	str(json, "cwd", dir, sizeof(dir));
	cJSON_Delete(json);
	/* the file can be left over from a crash and the number reused since */
	if (started[0] && atoll(started) != proc_stat(pid, 22))
		return false;
	if (!is_uuid(id) || !copy(w->claude, sizeof(w->claude), id))
		return false;
	if (dir[0] == '/')
		copy(w->cwd, sizeof(w->cwd), dir);

	snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
	ssize_t len = read_bytes(path, buf, sizeof(buf));
	for (ssize_t i = 0; i < len && n < 128; i += (ssize_t)strlen(buf + i) + 1)
		arg[n++] = buf + i;
	if (n > 1 && n < 128 && len < (ssize_t)sizeof(buf) - 1)
		claude_options(arg + 1, n - 1, w->opts, sizeof(w->opts));
	return true;
}

/* The name as written in the settings, or NULL. The kernel only keeps the
 * first 15 characters of a process name. */
static const char *conf_program(const char *name) {
	for (int i = 0; i < conf.nprogram; i++)
		if (!strcmp(name, conf.program[i]) ||
			(strlen(name) == 15 && !strncmp(name, conf.program[i], 15)))
			return conf.program[i];
	return NULL;
}

/* Works out how a window could be opened again. */
static void identify(Win *w) {
	static const char *const shells[] = {"zsh", "bash", "fish", "sh", "dash",
										 "ksh", "nu",	"ash",	NULL};
	char name[64], path[64];
	const char *program;
	w->kind = 0;
	for (int i = 0; i < conf.nignore; i++)
		if (!strcmp(w->appid, conf.ignore[i]))
			return;
	if (w->swallowed || w->pid <= 0)
		return;

	proc_name(w->pid, name, sizeof(name));
	if (strcmp(name, "foot")) {
		w->kind = w->appid[0] ? 'a' : 0;
		return;
	}
	char args[4096];
	snprintf(path, sizeof(path), "/proc/%d/cmdline", w->pid);
	size_t arg0 = read_file(path, args, sizeof(args)) ? strlen(args) + 1 : 0;
	if (arg0 && arg0 < sizeof(args) - 1 &&
		(!strcmp(args + arg0, "--server") || !strcmp(args + arg0, "-s"))) {
		/* footclient: every window has the server's pid, so which shell is
		 * whose cannot be told. Reopen it as a plain terminal. */
		w->kind = 't';
		return;
	}
	int shell = proc_child(w->pid);
	if (shell <= 0)
		return;
	snprintf(path, sizeof(path), "/proc/%d/cwd", shell);
	ssize_t n = readlink(path, w->cwd, sizeof(w->cwd) - 1);
	w->cwd[n > 0 ? n : 0] = '\0';
	proc_name(shell, name, sizeof(name));
	if (!in_list(name, shells)) {
		if ((program = conf_program(name))) {
			w->kind = 't';
			copy(w->program, sizeof(w->program), program);
		}
		return;
	}
	w->kind = 't';

	int front = (int)proc_stat(shell, 8);
	if (front <= 0 || front == shell)
		return;
	if (claude_id(front, w) || claude_id(proc_child(front), w))
		return;
	proc_name(front, name, sizeof(name));
	if ((program = conf_program(name)))
		copy(w->program, sizeof(w->program), program);
}

static Win *by_id(State *s, int id) {
	for (int i = 0; id > 0 && i < s->nwin; i++)
		if (s->win[i].id == id)
			return &s->win[i];
	return NULL;
}

/* Fills in what mango only knows while a window is in its normal state. */
static bool read_state(State *s, State *prev) {
	if (!read_windows(s) || !read_monitors(s, true))
		return false;
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i], *old = prev ? by_id(prev, w->id) : NULL;
		identify(w);
		if (old) {
			w->rank = old->rank;
			if (w->minimized && !w->tags)
				w->tags = old->tags;
		}
		const int rect[4] = {w->x, w->y, w->w, w->h};
		if (old && old->unseen && old->tags == w->tags &&
			!strcmp(old->monitor, w->monitor) &&
			!memcmp(rect, old->fake, sizeof(rect))) {
			w->unseen = true;
			memcpy(w->fake, rect, sizeof(rect));
			w->x = old->x;
			w->y = old->y;
			w->w = old->w;
			w->h = old->h;
		}
		if (w->fullscreen || w->maximized) {
			w->vague = !old || old->vague;
			if (!w->vague) {
				w->x = old->x;
				w->y = old->y;
				w->w = old->w;
				w->h = old->h;
			}
		}
		if (w->focused && (!old || !old->focused))
			w->rank = ++rank_counter;
	}
	return true;
}

/* ---------- state file ---------- */

static int mango_pid(void) {
	const char *p = strrchr(sock_path, '/');
	int pid = 0;
	return p && sscanf(p, "/mango-%d.sock", &pid) == 1 ? pid : 0;
}

static void instance_name(char *buf, size_t size) {
	char boot[64];
	if (!read_file("/proc/sys/kernel/random/boot_id", boot, sizeof(boot)))
		boot[0] = '\0';
	boot[strcspn(boot, "\n")] = '\0';
	snprintf(buf, size, "%s:%d:%lld", boot, mango_pid(),
			 proc_stat(mango_pid(), 22));
}

/* ~/.local/state/mango, private to the user. */
static bool state_dir(char *buf, size_t size) {
	const char *base = getenv("XDG_STATE_HOME");
	char tmp[PATH_MAX];
	struct stat st;
	int n = base && base[0] == '/'
				? snprintf(tmp, sizeof(tmp), "%s/mango", base)
				: snprintf(tmp, sizeof(tmp), "%s/.local/state/mango", home());
	if (n < 0 || (size_t)n >= sizeof(tmp) || !copy(buf, size, tmp))
		return false;
	for (char *p = tmp + 1; *p; p++)
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0700);
			*p = '/';
		}
	mkdir(tmp, 0700);
	return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid();
}

static bool state_path(char *buf, size_t size, const char *name) {
	char dir[PATH_MAX - 64];
	int n = state_dir(dir, sizeof(dir))
				? snprintf(buf, size, "%s/%s", dir, name)
				: -1;
	return n > 0 && (size_t)n < size;
}

static bool write_private(const char *name, const char *text) {
	char path[PATH_MAX], tmp[PATH_MAX + 8];
	if (!state_path(path, sizeof(path), name))
		return false;
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	unlink(tmp);
	int fd =
		open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	size_t len = strlen(text), done = 0;
	while (done < len) {
		ssize_t n = write(fd, text + done, len - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		done += (size_t)n;
	}
	bool ok = done == len && fsync(fd) == 0;
	ok = close(fd) == 0 && ok;
	if (ok)
		ok = rename(tmp, path) == 0;
	/* without this a power cut could bring the old file back */
	if (ok) {
		*strrchr(path, '/') = '\0';
		if ((fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
			fsync(fd);
			close(fd);
		}
	}
	if (!ok)
		unlink(tmp);
	return ok;
}

static char *read_private(const char *path) {
	struct stat st;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	char *buf = NULL;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
		!(st.st_mode & (S_IWGRP | S_IWOTH)) && st.st_size < (8 << 20) &&
		(buf = malloc((size_t)st.st_size + 1))) {
		ssize_t n = read(fd, buf, (size_t)st.st_size);
		buf[n > 0 ? n : 0] = '\0';
	} else {
		say("ignoring %s: not a private file of this user", path);
	}
	close(fd);
	return buf;
}

static char *state_text(const State *s) {
	cJSON *root = cJSON_CreateObject();
	cJSON_AddNumberToObject(root, "version", 1);
	cJSON_AddStringToObject(root, "instance", s->instance);
	cJSON *mons = cJSON_AddArrayToObject(root, "monitors");
	for (int i = 0; i < s->nmon; i++) {
		const Mon *m = &s->mon[i];
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "name", m->name);
		cJSON_AddNumberToObject(o, "x", m->x);
		cJSON_AddNumberToObject(o, "y", m->y);
		cJSON_AddNumberToObject(o, "width", m->w);
		cJSON_AddNumberToObject(o, "height", m->h);
		cJSON_AddBoolToObject(o, "active", m->focused);
		cJSON_AddItemToObject(o, "active_tags", tag_list(m->active));
		cJSON *l = cJSON_AddArrayToObject(o, "layouts");
		for (int t = 1; t <= MAX_TAG; t++)
			cJSON_AddItemToArray(l, cJSON_CreateString(m->layout[t]));
		cJSON_AddItemToArray(mons, o);
	}
	cJSON *wins = cJSON_AddArrayToObject(root, "windows");
	for (int i = 0; i < s->nwin; i++) {
		const Win *w = &s->win[i];
		cJSON *o = cJSON_CreateObject();
		char kind[2] = {w->kind, '\0'};
		int same = 0;
		for (int j = 0; j < s->nwin; j++)
			same += !strcmp(s->win[j].appid, w->appid);
		cJSON_AddNumberToObject(o, "id", w->id);
		cJSON_AddStringToObject(o, "kind", kind);
		cJSON_AddStringToObject(o, "appid", w->appid);
		/* titles say a lot about the user, keep them only to tell several
		 * windows of one application apart */
		if (w->kind == 'a' && same > 1)
			cJSON_AddStringToObject(o, "title", w->title);
		if (w->cwd[0])
			cJSON_AddStringToObject(o, "cwd", w->cwd);
		if (w->claude[0])
			cJSON_AddStringToObject(o, "claude", w->claude);
		if (w->opts[0])
			cJSON_AddStringToObject(o, "claude_options", w->opts);
		if (w->program[0])
			cJSON_AddStringToObject(o, "program", w->program);
		cJSON_AddStringToObject(o, "monitor", w->monitor);
		cJSON_AddItemToObject(o, "tags", tag_list(w->tags));
		cJSON_AddNumberToObject(o, "x", w->x);
		cJSON_AddNumberToObject(o, "y", w->y);
		cJSON_AddNumberToObject(o, "width", w->w);
		cJSON_AddNumberToObject(o, "height", w->h);
		cJSON_AddNumberToObject(o, "scroller_proportion", w->prop);
		cJSON_AddNumberToObject(o, "rank", w->rank);
		if (w->unseen)
			cJSON_AddItemToObject(o, "unseen",
								  cJSON_CreateIntArray(w->fake, 4));
		if (w->group_of >= 0)
			cJSON_AddNumberToObject(o, "group_of", w->group_of);
		const struct {
			const char *key;
			bool on;
		} flags[] = {{"is_floating", w->floating},
					 {"is_fullscreen", w->fullscreen},
					 {"is_maximized", w->maximized},
					 {"is_minimized", w->minimized},
					 {"is_global", w->global},
					 {"is_overlay", w->overlay},
					 {"is_fakefullscreen", w->fakefs},
					 {"is_group", w->group},
					 {"is_group_focus", w->group_shown},
					 {"is_focused", w->focused},
					 {"vague", w->vague}};
		for (size_t f = 0; f < sizeof(flags) / sizeof(*flags); f++)
			if (flags[f].on)
				cJSON_AddTrueToObject(o, flags[f].key);
		cJSON_AddItemToArray(wins, o);
	}
	char *text = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	return text;
}

static bool load_state(State *s, const char *path) {
	char *text = read_private(path);
	cJSON *root = text ? cJSON_Parse(text) : NULL;
	const cJSON *o, *l;
	free(text);
	memset(s, 0, sizeof(*s));
	if (!root || num(root, "version", 0) != 1) {
		cJSON_Delete(root);
		return false;
	}
	str(root, "instance", s->instance, sizeof(s->instance));
	cJSON_ArrayForEach(o, cJSON_GetObjectItemCaseSensitive(root, "monitors")) {
		if (s->nmon == MAX_MON)
			break;
		Mon *m = &s->mon[s->nmon++];
		str(o, "name", m->name, sizeof(m->name));
		m->x = num(o, "x", 0);
		m->y = num(o, "y", 0);
		m->w = num(o, "width", 0);
		m->h = num(o, "height", 0);
		m->focused = flag(o, "active");
		m->active =
			tag_mask(cJSON_GetObjectItemCaseSensitive(o, "active_tags"));
		int t = 1;
		cJSON_ArrayForEach(l, cJSON_GetObjectItemCaseSensitive(o, "layouts")) {
			if (t > MAX_TAG)
				break;
			copy(m->layout[t++], sizeof(m->layout[0]), cJSON_GetStringValue(l));
		}
	}
	cJSON_ArrayForEach(o, cJSON_GetObjectItemCaseSensitive(root, "windows")) {
		char kind[4], opts[sizeof(s->win[0].opts)];
		const char *part[128];
		if (s->nwin == MAX_WIN)
			break;
		Win *w = &s->win[s->nwin++];
		win_common(o, w);
		str(o, "kind", kind, sizeof(kind));
		w->kind = kind[0] == 't' || kind[0] == 'a' ? kind[0] : 0;
		str(o, "cwd", w->cwd, sizeof(w->cwd));
		str(o, "claude", w->claude, sizeof(w->claude));
		str(o, "claude_options", opts, sizeof(opts));
		claude_options(part, split_lines(opts, part, 128), w->opts,
					   sizeof(w->opts));
		str(o, "program", w->program, sizeof(w->program));
		w->rank = (unsigned)num(o, "rank", 0);
		w->group_of = num(o, "group_of", -1);
		l = cJSON_GetObjectItemCaseSensitive(o, "unseen");
		w->unseen = cJSON_GetArraySize(l) == 4;
		for (int i = 0; w->unseen && i < 4; i++)
			w->fake[i] = to_int(cJSON_GetArrayItem(l, i), 0);
		if (w->rank > rank_counter)
			rank_counter = w->rank;
		if (!is_uuid(w->claude))
			w->claude[0] = '\0';
		if (!conf_program(w->program))
			w->program[0] = '\0';
	}
	for (int i = 0; i < s->nwin; i++)
		if (s->win[i].group_of >= s->nwin || s->win[i].group_of == i)
			s->win[i].group_of = -1;
	cJSON_Delete(root);
	return true;
}

/* ---------- settings: ~/.config/mango-session.conf ---------- */

static void load_conf(void) {
	const char *base = getenv("XDG_CONFIG_HOME");
	char path[PATH_MAX], line[1400];
	if (base && base[0] == '/')
		snprintf(path, sizeof(path), "%s/mango-session.conf", base);
	else
		snprintf(path, sizeof(path), "%s/.config/mango-session.conf", home());
	FILE *f = fopen(path, "re");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *key = line + strspn(line, " \t"), *value = strchr(key, '=');
		if (*key == '#' || !value)
			continue;
		*value++ = '\0';
		value += strspn(value, " \t");
		value[strcspn(value, "\r\n")] = '\0';
		key[strcspn(key, " \t")] = '\0';
		bool ok = true;
		if (!strcmp(key, "ignore") && conf.nignore < MAX_CONF) {
			ok = copy(conf.ignore[conf.nignore], sizeof(conf.ignore[0]), value);
			conf.nignore += ok;
		} else if (!strcmp(key, "program") && conf.nprogram < MAX_CONF) {
			ok = copy(conf.program[conf.nprogram], sizeof(conf.program[0]),
					  value);
			conf.nprogram += ok;
		} else if (!strcmp(key, "command") && conf.ncommand < MAX_CONF &&
				   strchr(value, '|')) {
			char *cmd = strchr(value, '|');
			*cmd++ = '\0';
			/* half a command could do anything, so all or nothing */
			ok =
				copy(conf.app[conf.ncommand], sizeof(conf.app[0]), value) &&
				copy(conf.command[conf.ncommand], sizeof(conf.command[0]), cmd);
			conf.ncommand += ok;
		} else {
			say("%s: do not understand \"%s\"", path, key);
		}
		if (!ok)
			say("%s: this \"%s\" line is too long", path, key);
	}
	fclose(f);
}

/* ---------- starting programs ---------- */

static pid_t launch(char *const argv[]) {
	pid_t pid = fork();
	if (pid)
		return pid;
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	setsid();
	umask(user_umask);
	int null = open("/dev/null", O_RDWR);
	if (null >= 0) {
		dup2(null, 0);
		dup2(null, 1);
		dup2(null, 2);
		if (null > 2)
			close(null);
	}
	execvp(argv[0], argv);
	_exit(127);
}

/* A conversation without any message has no transcript and cannot be resumed.
 */
static bool claude_saved(const char *id) {
	char pattern[PATH_MAX];
	glob_t g;
	snprintf(pattern, sizeof(pattern), "%s/.claude/projects/*/%s.jsonl", home(),
			 id);
	bool found = glob(pattern, GLOB_NOSORT, NULL, &g) == 0;
	globfree(&g);
	return found;
}

static pid_t launch_terminal(Win *w) {
	const char *shell = getenv("SHELL");
	struct stat st;
	char *argv[160], opts[sizeof(w->opts)];
	int n = 0;
	if (!shell || shell[0] != '/')
		shell = "/bin/sh";
	argv[n++] = "foot";
	argv[n++] = "-T";
	argv[n++] = w->token;
	if (w->appid[0] && strcmp(w->appid, "foot") && w->appid[0] != '-') {
		argv[n++] = "-a";
		argv[n++] = w->appid;
	}
	argv[n++] = "-D";
	argv[n++] =
		w->cwd[0] == '/' && stat(w->cwd, &st) == 0 && S_ISDIR(st.st_mode)
			? w->cwd
			: (char *)home();
	/* The values are passed as arguments, never pasted into the script. */
	const char *base = strrchr(shell, '/') + 1, *run = shell;
	if (!strcmp(base, "fish") || !strcmp(base, "nu"))
		run = "/bin/sh"; /* those do not know $1 and $0 */
	if (w->claude[0]) {
		argv[n++] = (char *)run;
		argv[n++] = "-ic";
		argv[n++] = claude_saved(w->claude)
						? "id=$1; shift; claude --resume \"$id\" \"$@\"; "
						  "exec \"$0\""
						: "shift; claude \"$@\"; exec \"$0\"";
		argv[n++] = (char *)shell;
		argv[n++] = w->claude;
		copy(opts, sizeof(opts), w->opts);
		n += split_lines(opts, (const char **)argv + n, 128);
	} else if (w->program[0]) {
		argv[n++] = (char *)run;
		argv[n++] = "-ic";
		argv[n++] = "\"$1\"; exec \"$0\"";
		argv[n++] = (char *)shell;
		argv[n++] = w->program;
	}
	argv[n] = NULL;
	return launch(argv);
}

static bool safe_name(const char *s) {
	if (!*s)
		return false;
	for (; *s; s++)
		if (!isalnum((unsigned char)*s) && !strchr("._-", *s))
			return false;
	return true;
}

/* Exec= line of a desktop file, also when only StartupWMClass matches. One that
 * is not in the menu is a helper or needs a file to open. */
static bool desktop_exec(const char *file, const char *appid, bool by_name,
						 char *exec, size_t size) {
	char line[2048];
	bool in_entry = false, match = by_name, usable = true;
	FILE *f = fopen(file, "re");
	if (!f)
		return false;
	exec[0] = '\0';
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '[')
			in_entry = !strcmp(line, "[Desktop Entry]");
		else if (!in_entry)
			continue;
		else if (!strncmp(line, "Exec=", 5))
			copy(exec, size, line + 5);
		else if (!strncmp(line, "StartupWMClass=", 15))
			match = match || !strcmp(line + 15, appid);
		else if (!strcmp(line, "Terminal=true") ||
				 !strcmp(line, "NoDisplay=true") ||
				 !strcmp(line, "Hidden=true"))
			usable = false;
	}
	fclose(f);
	return match && usable && exec[0];
}

static bool find_exec(const char *appid, char *exec, size_t size) {
	const char *data_home = getenv("XDG_DATA_HOME");
	const char *data_dirs = getenv("XDG_DATA_DIRS");
	char dirs[16384], path[PATH_MAX];
	if (!safe_name(appid))
		return false;
	int n = snprintf(dirs, sizeof(dirs), "%s%s:%s",
					 data_home && *data_home ? data_home : home(),
					 data_home && *data_home ? "" : "/.local/share",
					 data_dirs && *data_dirs ? data_dirs
											 : "/usr/local/share:/usr/share");
	if (n < 0 || (size_t)n >= sizeof(dirs))
		return false;
	for (int pass = 0; pass < 2; pass++) {
		char list[sizeof(dirs)], *save = NULL;
		memcpy(list, dirs, sizeof(list));
		for (char *d = strtok_r(list, ":", &save); d;
			 d = strtok_r(NULL, ":", &save)) {
			if (pass == 0) {
				snprintf(path, sizeof(path), "%.3000s/applications/%s.desktop",
						 d, appid);
				if (desktop_exec(path, appid, true, exec, size))
					return true;
				continue;
			}
			snprintf(path, sizeof(path), "%.3000s/applications", d);
			DIR *dir = opendir(path);
			struct dirent *e;
			while (dir && (e = readdir(dir))) {
				size_t len = strlen(e->d_name);
				if (len < 9 || strcmp(e->d_name + len - 8, ".desktop"))
					continue;
				snprintf(path, sizeof(path), "%.3000s/applications/%s", d,
						 e->d_name);
				if (desktop_exec(path, appid, false, exec, size)) {
					closedir(dir);
					return true;
				}
			}
			if (dir)
				closedir(dir);
		}
	}
	return false;
}

/* Splits an Exec= line in place, dropping field codes such as %U. */
static int split_exec(char *s, char **argv, int max) {
	int n = 0;
	while (n < max - 1) {
		s += strspn(s, " \t");
		if (!*s)
			break;
		char *out = s, *start = s, quote = 0;
		bool field = false;
		for (; *s && (quote || (*s != ' ' && *s != '\t')); s++) {
			if (*s == '"' || *s == '\'') {
				if (!quote) {
					quote = *s;
					continue;
				}
				if (quote == *s) {
					quote = 0;
					continue;
				}
			}
			if (*s == '\\' && s[1]) {
				s++;
			} else if (*s == '%' && s[1]) {
				s++;
				if (*s != '%') {
					field = true;
					continue;
				}
			}
			*out++ = *s;
		}
		bool more = *s;
		*out = '\0';
		if (out > start || !field)
			argv[n++] = start;
		if (!more)
			break;
		s++;
	}
	argv[n] = NULL;
	return n;
}

/* ---------- putting windows in place ---------- */

/* Terminals open in about 0.1 s, but not on a machine that is still busy
 * starting. One that failed is noticed at once, see reap(). */
#define TERM_WAIT_MS 20000
#define APP_WAIT_MS 20000
/* windows of one application get their titles late */
#define APP_TITLE_MS 1000
/* after its last new window, no more will come */
#define APP_GIVE_UP_MS 3000
/* the user is working by now, do not switch tags */
#define LATE_MS 5000
/* after this open everything at once, speed matters more than which window of a
 * background tag has the focus */
#define ORDER_MS 3000

static State *live; /* scratch copy of the running compositor */

static struct {
	const char *name;
	const char *command; /* from the settings, else exec is used */
	char exec[2048];
	bool ruled;
	int seen;
	long changed;
} app[MAX_WIN];
static int napp;

static Mon *find_mon(State *s, const char *name) {
	for (int i = 0; i < s->nmon; i++)
		if (!strcmp(s->mon[i].name, name))
			return &s->mon[i];
	return NULL;
}

static bool in_view(State *s, const Win *w) {
	const Mon *m = find_mon(s, w->monitor);
	return m && m->active & w->tags;
}

/* The rules are in place, so windows open on their tag without showing it. */
static bool background;

static int count_app(const State *s, const char *appid) {
	int n = 0;
	for (int i = 0; i < s->nwin; i++)
		n += s->win[i].kind == 'a' && !strcmp(s->win[i].appid, appid);
	return n;
}

static Win *refresh(int id) {
	return read_windows(live) ? by_id(live, id) : NULL;
}

static bool tiled(const Win *w) {
	return !w->floating && !w->minimized && w->group_of < 0;
}

/* The saved rectangle is how the window looked on this tag. */
static bool exact(const Win *w) {
	return !w->vague && !(w->tags & (w->tags - 1));
}

static void go_to(const char *mon, int tag) {
	Mon *m = read_monitors(live, false) ? find_mon(live, mon) : NULL;
	if (m && !m->focused)
		dispatch("focusmon,^%s$", mon);
	/* viewing the current tag again can jump back to the previous one */
	if (m && m->active != 1u << (tag - 1))
		dispatch("view,%d", tag);
}

static void to_tag(int id, unsigned mask) {
	char text[128];
	if (mask)
		dispatch("tagsilent,%s client,%d", tag_text(mask, text, sizeof(text)),
				 id);
}

/* Changes one tiled window until it has the wanted size. mango takes one such
 * change per frame and drops the rest without saying so, and which way an edge
 * moves depends on the layout, so look at the result. Returns false for a size
 * the layout cannot have; rounding makes 2 pixels normal. */
static bool fit(const Win *want, bool do_w, bool do_h) {
	double gain[2] = {1, 1}; /* pixels the size changes per pixel asked for */
	int bad[2] = {0, 0}, idle = 0, close = 0;
	bool on[2] = {do_w, do_h};
	Win *w = refresh(want->cur);
	for (int try = 0; w && try < 12 && idle < 5; try++) {
		int before[2] = {want->w - w->w, want->h - w->h}, step[2], off = 0;
		for (int a = 0; a < 2; a++) {
			step[a] = 0;
			if (!on[a] || bad[a] >= 3 || !before[a])
				continue;
			off += abs(before[a]);
			step[a] = (int)(before[a] / gain[a]);
			if (!step[a])
				step[a] = (before[a] > 0) == (gain[a] > 0) ? 1 : -1;
		}
		if (!off || (off <= 2 && close++))
			return true;
		dispatch("resizewin,%+d,%+d client,%d", step[0], step[1], want->cur);
		if (!(w = refresh(want->cur)))
			return true;
		int after[2] = {want->w - w->w, want->h - w->h};
		if (after[0] == before[0] && after[1] == before[1]) {
			idle++; /* same frame, or a size this layout cannot have */
			sleep_ms(5);
			continue;
		}
		idle = 0;
		for (int a = 0; a < 2; a++) {
			int moved = before[a] - after[a];
			if (!step[a] || !moved)
				continue;
			gain[a] = (double)moved / step[a];
			if (fabs(gain[a]) < 0.2)
				gain[a] = gain[a] < 0 ? -0.2 : 0.2;
			bad[a] += abs(after[a]) >= abs(before[a]);
		}
	}
	return close;
}

/* Another tag of the monitor to park windows on, preferably one whose layout
 * does not remember them. */
static int spare_tag(const Mon *m, int tag) {
	for (int t = 1; t <= 9; t++)
		if (t != tag && strcmp(m->layout[t], "dwindle") &&
			!strstr(m->layout[t], "scroller"))
			return t;
	return tag == 1 ? 2 : 1;
}

/* Finds a straight cut through a set of windows. */
static bool find_cut(Win **set, int n, bool *vertical, int *pos) {
	for (int axis = 0; axis < 2; axis++)
		for (int i = 0; i < n; i++) {
			int c = axis ? set[i]->y : set[i]->x, before = 0;
			bool clean = true;
			for (int j = 0; j < n && clean; j++) {
				int a = axis ? set[j]->y : set[j]->x;
				int b = a + (axis ? set[j]->h : set[j]->w);
				before += b <= c;
				clean = a >= c || b <= c;
			}
			if (clean && before) {
				*vertical = axis == 0;
				*pos = c;
				return true;
			}
		}
	return false;
}

/* Moves the windows before the cut to the front, returns how many there are. */
static int split_set(Win **set, int n, bool vertical, int pos) {
	int k = 0;
	for (int i = 0; i < n; i++)
		if ((vertical ? set[i]->x : set[i]->y) < pos) {
			Win *t = set[i];
			memmove(&set[k + 1], &set[k], (size_t)(i - k) * sizeof(*set));
			set[k++] = t;
		}
	return k;
}

static bool can_grow(Win **set, int n) {
	bool vertical;
	int pos;
	if (n <= 1)
		return true;
	if (!find_cut(set, n, &vertical, &pos))
		return false;
	int k = split_set(set, n, vertical, pos);
	return k > 0 && k < n && can_grow(set, k) && can_grow(set + k, n - k);
}

/* Which way mango splits depends on its settings, the window's shape and the
 * mouse, so correct it afterwards. */
static void turn_split(const Win *first, const Win *second, bool vertical) {
	for (int step = 0; step < 2; step++) {
		if (!read_windows(live))
			return;
		Win *a = by_id(live, first->cur), *b = by_id(live, second->cur);
		if (!a || !b)
			return;
		if (step == 0 && (a->x != b->x) != vertical)
			dispatch("dwindle_toggle_current_split client,%d", b->id);
		if (step == 1 && (vertical ? a->x > b->x : a->y > b->y))
			dispatch("exchange_client,%s client,%d", vertical ? "left" : "up",
					 a->id);
	}
}

/* Rebuilds a dwindle tree. The first window already fills the whole area; split
 * it the way the saved rectangles were split, fix the ratio while both halves
 * are single windows, then do the same inside each half. */
static void grow(Win **set, int n, int tag) {
	bool vertical;
	int pos;
	if (n <= 1 || !find_cut(set, n, &vertical, &pos))
		return;
	int k = split_set(set, n, vertical, pos), lo = INT_MAX, hi = INT_MIN;
	for (int i = 0; i < k; i++) {
		int a = vertical ? set[i]->x : set[i]->y;
		int b = a + (vertical ? set[i]->w : set[i]->h);
		lo = a < lo ? a : lo;
		hi = b > hi ? b : hi;
	}
	dispatch("focusid client,%d", set[0]->cur);
	to_tag(set[k]->cur, 1u << (tag - 1));
	turn_split(set[0], set[k], vertical);
	Win half = *set[0];
	half.w = half.h = hi - lo;
	fit(&half, vertical, !vertical);
	grow(set, k, tag);
	grow(set + k, n - k, tag);
}

/* Joining goes by direction, so only the windows involved may be on the tag.
 * The visible member joins last because the last one is shown. */
static void join_group(State *s, Win *shown, const Mon *m, int tag) {
	Win *member[MAX_WIN];
	int parked[MAX_WIN], nparked = 0, n = 0, spare = spare_tag(m, tag);
	unsigned masks[MAX_WIN];
	for (int i = 0; i < s->nwin; i++)
		if (s->win[i].group_of >= 0 && &s->win[s->win[i].group_of] == shown &&
			s->win[i].cur)
			member[n++] = &s->win[i];
	if (!n)
		return;
	member[n++] = shown;
	go_to(m->name, tag);
	dispatch("setlayout,tile");
	read_windows(live);
	for (int i = 0; i < live->nwin; i++) {
		Win *w = &live->win[i];
		if (strcmp(w->monitor, m->name) || !(w->tags & 1u << (tag - 1)) ||
			!tiled(w) || w->id == member[0]->cur)
			continue;
		masks[nparked] = w->tags;
		parked[nparked++] = w->id;
	}
	for (int i = 0; i < nparked; i++)
		to_tag(parked[i], 1u << (spare - 1));
	for (int i = 1; i < n; i++) {
		to_tag(member[i]->cur, 1u << (tag - 1));
		read_windows(live);
		Win *a = by_id(live, member[i]->cur),
			*b = by_id(live, member[i - 1]->cur);
		if (!a || !b)
			break;
		const char *dir = b->x + b->w <= a->x	? "left"
						  : a->x + a->w <= b->x ? "right"
						  : b->y < a->y			? "up"
												: "down";
		dispatch("groupjoin,%s client,%d", dir, a->id);
	}
	for (int i = 0; i < nparked; i++)
		to_tag(parked[i], masks[i]);
}

/* mango's list order is the tiling order; zoom moves a window to the front. */
static void order(Win **want, int n, const char *mon, int tag) {
	bool same = true;
	int k = 0;
	read_windows(live);
	for (int i = 0; i < live->nwin; i++)
		for (int j = 0; j < n; j++)
			if (live->win[i].id == want[j]->cur)
				same = same && j == k++;
	if (same)
		return;
	dispatch("setlayout,tile");
	for (int j = n - 1; j >= 0; j--) {
		read_windows(live);
		for (int i = 0; i < live->nwin; i++) {
			Win *w = &live->win[i];
			if (strcmp(w->monitor, mon) || !(w->tags & 1u << (tag - 1)) ||
				!tiled(w))
				continue;
			/* zoom on the first window would move the second one instead */
			if (w->id != want[j]->cur)
				dispatch("zoom client,%d", want[j]->cur);
			break;
		}
	}
}

/* How many windows are in the master area. The first window always is; the last
 * one is not, unless all of them are. */
static int masters(Win **set, int n, bool vertical) {
	bool from_end = exact(set[n - 1]), all = true;
	const Win *ref = from_end ? set[n - 1] : set[0];
	int count = 1;
	for (int i = 0; i < n; i++) {
		bool same = vertical ? set[i]->y == ref->y : set[i]->x == ref->x;
		all = all && same && exact(set[i]);
		if (exact(set[i]) && exact(ref) && same != from_end)
			count = i + 1;
	}
	return all ? n : count;
}

/* Rectangles of a tag that was never shown are not real. */
static bool overlapping(Win **set, int n) {
	for (int i = 0; i < n; i++)
		for (int j = 0; j < i; j++)
			if (exact(set[i]) && exact(set[j]) &&
				set[i]->x < set[j]->x + set[j]->w &&
				set[j]->x < set[i]->x + set[i]->w &&
				set[i]->y < set[j]->y + set[j]->h &&
				set[j]->y < set[i]->y + set[i]->h)
				return true;
	return false;
}

static void arrange_tile(Win **set, int n, bool vertical) {
	Win *cur[MAX_WIN];
	int want = masters(set, n, vertical);
	read_windows(live);
	for (int i = 0; i < n; i++)
		if (!(cur[i] = by_id(live, set[i]->cur)))
			return;
	int have = masters(cur, n, vertical);
	if (have != want) {
		/* a single column does not tell the count, start from none */
		if (have == n) {
			dispatch("incnmaster,-1000");
			have = 0;
		}
		dispatch("incnmaster,%+d", want - have);
	}
	/* the split first, then the windows that share a column */
	for (int i = 0; want < n && i < n; i++)
		if (exact(set[i])) {
			fit(set[i], !vertical, vertical);
			break;
		}
	for (int i = 0; i < n; i++)
		if (i + 1 != want && i + 1 != n && exact(set[i]))
			fit(set[i], vertical, !vertical);
}

/* A scroller tag stays where it is as long as the focused window is completely
 * on the screen. So give a window its old position before it is tiled: let it
 * float for a moment, move it and tile it again. Works in the background too.
 */
static void set_scroll(const Win *w) {
	if (!exact(w) || w->fullscreen || w->maximized || w->w <= 0 || w->h <= 0)
		return;
	dispatch("togglefloating client,%d", w->cur);
	const Win *n = refresh(w->cur);
	if (!n || !n->floating)
		return;
	dispatch("resizewin,%+d,%+d client,%d", w->w - n->w, w->h - n->h, w->cur);
	if ((n = refresh(w->cur)))
		dispatch("movewin,%+d,%+d client,%d", w->x - n->x, w->y - n->y, w->cur);
	dispatch("togglefloating client,%d", w->cur);
}

static bool same_column(const Win *a, const Win *b, bool vertical) {
	return exact(a) && exact(b) && (vertical ? a->y == b->y : a->x == b->x);
}

static void arrange_scroller(Win **set, int n, bool vertical) {
	for (int i = 0; i < n; i++)
		if (set[i]->prop > 0)
			dispatch("set_proportion,%.6f client,%d", set[i]->prop,
					 set[i]->cur);
	for (int i = 1; i < n; i++)
		if (same_column(set[i], set[i - 1], vertical))
			dispatch("scroller_stack,%s client,%d", vertical ? "up" : "left",
					 set[i]->cur);
}

/* Whatever is still off. Resizing one window can move its neighbours, so go
 * around twice. */
static void fit_all(Win **set, int n) {
	bool stuck[MAX_WIN] = {0};
	for (int i = 0; i < 2 * n; i++)
		if (exact(set[i % n]) && !stuck[i % n])
			stuck[i % n] = !fit(set[i % n], true, true);
}

static bool inside(const Win *w, const Mon *m) {
	return w->x >= m->x && w->x + w->w <= m->x + m->w && w->y >= m->y &&
		   w->y + w->h <= m->y + m->h;
}

/* Scrolls a tag to where it was. Every window that was completely visible can
 * be the one that is put back in its place, the others follow. But mango can
 * decide to move it again, so look at the result and try the next one. If none
 * of them does it, going through the windows sometimes leads there as well. */
static void scroll_back(Win **set, int n, const Win *focus, const Mon *m,
						bool vertical) {
	const Win *mark = NULL;
	for (int i = 0; i < n && !mark; i++)
		if (exact(set[i]))
			mark = set[i];
	for (int i = -1; mark && i < 3 * n; i++) {
		const Win *w = i < 0 ? NULL : set[i % n];
		if (i >= 0 && i < n) {
			/* a floating window would leave its column */
			if ((i && same_column(w, set[i - 1], vertical)) ||
				(i + 1 < n && same_column(w, set[i + 1], vertical)) ||
				!inside(w, m))
				continue;
			dispatch("focusid client,%d", w->cur);
			set_scroll(w);
		} else if (i >= n) {
			dispatch("focusid client,%d", w->cur);
		}
		if (i < 2 * n)
			dispatch("focusid client,%d", focus->cur);
		w = refresh(mark->cur);
		if (!w || (abs(w->x - mark->x) <= 3 && abs(w->y - mark->y) <= 3))
			return;
	}
}

static bool on_screen(const Mon *mon, int nmon, const Win *w) {
	for (int i = 0; i < nmon; i++)
		if (!strcmp(mon[i].name, w->monitor))
			return mon[i].focused && mon[i].active & w->tags;
	return false;
}

/* zoom moves a window to the front of its tag and focuses it, also on a tag in
 * the background, but only while the shown tag has a tiled window. False means
 * there is none yet. */
static bool raise_hidden(Win **set, int n) {
	const Win *shown = NULL;
	if (!read_windows(live) || !read_monitors(live, false))
		return false;
	for (int i = 0; i < live->nwin; i++) {
		const Win *w = &live->win[i];
		if (tiled(w) && on_screen(live->mon, live->nmon, w) &&
			(!shown || w->focused))
			shown = w;
	}
	if (!shown)
		return false;
	for (int i = n - 1; i >= 0; i--) {
		dispatch("zoom client,%d", set[i]->cur);
		/* that also moved the focus to the monitor of this window */
		if (!i || strcmp(set[i]->monitor, shown->monitor))
			dispatch("focusid client,%d", shown->id);
	}
	return true;
}

static bool is_tile(const char *layout) {
	return !strcmp(layout, "tile") || !strcmp(layout, "right_tile") ||
		   !strcmp(layout, "vertical_tile");
}

/* All windows of one area have the same size, so nobody resized them. */
static bool even(Win **set, int n, bool vertical) {
	for (int i = 0; i < n; i++)
		if (!exact(set[i]) ||
			abs(vertical ? set[i]->w - set[0]->w : set[i]->h - set[0]->h) > 2)
			return false;
	return true;
}

/* mango's setting for the size of the master area, 0 when it is not known. It
 * counts one inner gap and both outer gaps; a bar can only make one of the two
 * margins larger than the gap. */
static double master_factor(Win **set, int n, int count, bool vertical,
							const Mon *m) {
	if (!m || count >= n || overlapping(set, n) || !exact(set[0]) ||
		!exact(set[count]))
		return 0;
	const Win *in = set[0], *out = set[count];
	int start = vertical ? m->y : m->x, size = vertical ? m->h : m->w;
	int a = (vertical ? in->y : in->x) - start, as = vertical ? in->h : in->w;
	int b = (vertical ? out->y : out->x) - start,
		bs = vertical ? out->h : out->w;
	int lo = a < b ? a : b, hi = a + as > b + bs ? a + as : b + bs;
	int inner = hi - lo - as - bs, outer = lo < size - hi ? lo : size - hi;
	double factor = (as + inner + 0.5) / (hi - lo + 2 * outer + inner);
	return factor >= 0.1 && factor <= 0.9 ? factor : 0;
}

static bool in_order(Win **want, int n) {
	int k = 0;
	if (!read_windows(live))
		return false;
	for (int i = 0; i < live->nwin; i++)
		for (int j = 0; j < n; j++)
			if (live->win[i].id == want[j]->cur && j != k++)
				return false;
	return true;
}

/* True when mango will show this tag the way it was, so it can stay in the
 * background. */
static bool as_saved(const Mon *saved, const Mon *now, int tag, Win **set,
					 int n, const Win *focus) {
	const char *layout = saved->layout[tag];
	bool vertical = strstr(layout, "vert");
	if (!safe_name(layout) || strcmp(layout, now->layout[tag]) ||
		!read_windows(live))
		return false;
	if (n < 2)
		return true;
	if (strstr(layout, "scroller")) {
		for (int i = 0; i < n; i++) {
			const Win *w = by_id(live, set[i]->cur);
			if (!w || fabs(w->prop - set[i]->prop) > 0.001)
				return false;
			/* two in one column */
			if (i && same_column(set[i], set[i - 1], vertical))
				return false;
		}
	} else if (is_tile(layout)) {
		/* rectangles of a tag that was never shown say nothing */
		if (!overlapping(set, n)) {
			int count = masters(set, n, vertical);
			if (!(master_factor(set, n, count, vertical, now) > 0) ||
				!even(set, count, vertical) ||
				!even(set + count, n - count, vertical))
				return false;
		}
	} else if (strcmp(layout, "monocle")) {
		return false;
	}
	bool ordered = in_order(set, n);
	if ((!ordered || (focus->rank && focus == set[0])) &&
		(!raise_hidden(set, ordered ? 1 : n) || !in_order(set, n)))
		return false;
	/* with every window in its old place mango has no reason to scroll */
	for (int i = 0; strstr(layout, "scroller") && i < n; i++)
		set_scroll(set[i]);
	return true;
}

static void arrange_tag(State *s, const Mon *saved, const Mon *now, int tag,
						bool force) {
	Win *set[MAX_WIN], *focus = NULL;
	const char *layout = saved->layout[tag];
	unsigned bit = 1u << (tag - 1);
	int n = 0;
	bool special = force;
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		if (!w->cur || strcmp(w->monitor, saved->name) || w->minimized ||
			first_tag(w->tags) != tag)
			continue;
		if (tiled(w))
			set[n++] = w;
		if (w->group_of < 0 && (!focus || w->rank > focus->rank))
			focus = w;
		special = special || w->fullscreen || w->maximized || w->fakefs;
	}
	/* outside a scroller, focusing another tiled window ends fullscreen. The
	 * one that had the focus may have been seen last a few seconds earlier. */
	for (int i = 0; focus && tiled(focus) && !strstr(layout, "scroller") &&
					!focus->fullscreen && !focus->maximized && i < n;
		 i++)
		if (set[i]->fullscreen || set[i]->maximized)
			focus = set[i];
	/* never seen with the focus: a scroller keeps the focused one in view */
	for (int i = 0; focus && !focus->rank && !inside(focus, now) && i < n &&
					strstr(layout, "scroller");
		 i++)
		if (inside(set[i], now))
			focus = set[i];
	if (!focus)
		return;
	/* only show the tag when there is something to do on it */
	bool known = safe_name(layout);
	if (n < 2 && !special && (!known || !strcmp(layout, now->layout[tag])))
		return;
	if (background && !special && now->active != bit &&
		as_saved(saved, now, tag, set, n, focus))
		return;

	go_to(now->name, tag);
	if (n > 1)
		order(set, n, now->name, tag);
	bool vertical = strstr(layout, "vert");
	bool dwindle = !strcmp(layout, "dwindle") && n > 1;
	Win *leaf[MAX_WIN];
	if (dwindle) {
		memcpy(leaf, set, sizeof(*set) * (size_t)n);
		dwindle = can_grow(leaf, n);
	}
	if (dwindle) {
		int spare = spare_tag(saved, tag);
		for (int i = 1; i < n; i++)
			to_tag(leaf[i]->cur, 1u << (spare - 1));
	}
	if (known)
		dispatch("setlayout,%s", layout);

	if (dwindle) {
		grow(leaf, n, tag);
		fit_all(set, n);
		for (int i = 0; i < n; i++)
			if (leaf[i]->tags != bit)
				to_tag(leaf[i]->cur, leaf[i]->tags);
	} else if (n > 1 && strstr(layout, "scroller")) {
		arrange_scroller(set, n, vertical);
		fit_all(set, n);
	} else if (n > 1 && !overlapping(set, strstr(layout, "deck") ? 2 : n)) {
		if (!strcmp(layout, "tile") || !strcmp(layout, "right_tile") ||
			!strcmp(layout, "vertical_tile"))
			arrange_tile(set, n, vertical);
		fit_all(set, n);
	}

	/* mango ignores these for a window without focus */
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		if (!w->cur || w->minimized || first_tag(w->tags) != tag ||
			strcmp(w->monitor, saved->name) ||
			!(w->fakefs || w->fullscreen || w->maximized))
			continue;
		dispatch("focusid client,%d", w->cur);
		dispatch("%s client,%d",
				 w->fullscreen	? "togglefullscreen"
				 : w->maximized ? "togglemaximizescreen"
								: "togglefakefullscreen",
				 w->cur);
	}
	dispatch("focusid client,%d", focus->cur);
	if (n > 1 && strstr(layout, "scroller"))
		scroll_back(set, n, focus, now, vertical);
}

/* A program that has ended without a window will not get one. */
static void reap(State *s) {
	pid_t pid;
	while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
		for (int i = 0; s && i < s->nwin; i++)
			if (s->win[i].child == pid && !s->win[i].cur)
				s->win[i].kind = 0;
}

/* Gives new windows of an application to the saved ones. Without a matching
 * title a dialog must not take the place of the main window, so prefer one that
 * floats if and only if the new one does. */
static void claim(State *s, const char *appid, bool any_title) {
	for (int i = 0; i < live->nwin; i++) {
		Win *n = &live->win[i], *best = NULL;
		int score = 0;
		bool taken = n->group_of >= 0 || strcmp(n->appid, appid);
		for (int j = 0; j < s->nwin; j++)
			taken = taken || s->win[j].cur == n->id;
		for (int j = 0; j < s->nwin && !taken; j++) {
			Win *w = &s->win[j];
			if (w->kind != 'a' || w->cur || strcmp(w->appid, appid))
				continue;
			int points = w->title[0] && !strcmp(w->title, n->title) ? 3
						 : !any_title								? 0
						 : w->floating == n->floating				? 2
																	: 1;
			if (points > score) {
				score = points;
				best = w;
			}
		}
		if (best)
			best->cur = n->id;
	}
}

/* Which window is which can take a second to find out. If they all belong on
 * other tags, do not leave them in view until then. */
static void send_away(State *s, const char *appid) {
	for (int i = 0; i < live->nwin; i++) {
		const Win *n = &live->win[i], *to = NULL;
		bool stay = n->group_of >= 0 || strcmp(n->appid, appid);
		for (int j = 0; j < s->nwin && !stay; j++) {
			const Win *w = &s->win[j];
			stay = w->cur == n->id;
			if (w->kind != 'a' || w->cur || strcmp(w->appid, appid))
				continue;
			stay =
				stay || (n->tags & w->tags && !strcmp(n->monitor, w->monitor));
			if (w->tags && (!to || (to->floating && !w->floating)))
				to = w;
		}
		if (!stay && to && !strcmp(n->monitor, to->monitor))
			to_tag(n->id, to->tags);
	}
}

/* The title was only there to recognize the window. Many shells never set one,
 * so put back what foot itself would show. */
static void plain_title(int foot) {
	static const char text[] = "\033]2;foot\033\\";
	char path[64];
	int shell = proc_child(foot);
	if (shell <= 0)
		return;
	snprintf(path, sizeof(path), "/proc/%d/fd/0", shell);
	int fd = open(path, O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return;
	if (isatty(fd) && write(fd, text, sizeof(text) - 1) < 0)
		say("cannot set a title: %s", strerror(errno));
	close(fd);
}

/* Corrects whatever the rules did not manage. */
static void place(const Win *w) {
	Win *n = refresh(w->cur);
	if (!n)
		return;
	if (strcmp(n->monitor, w->monitor) && safe_name(w->monitor) &&
		find_mon(live, w->monitor)) {
		dispatch("tagmon,^%s$ client,%d", w->monitor, w->cur);
		if (!(n = refresh(w->cur)))
			return;
	}
	bool float_it = n->floating != w->floating, global = n->global;
	bool overlay = n->overlay;
	if (n->tags != w->tags)
		to_tag(w->cur, w->tags);
	if (float_it)
		dispatch("togglefloating client,%d", w->cur);
	if (w->floating && w->w > 0 && w->h > 0 && (n = refresh(w->cur))) {
		if (n->w != w->w || n->h != w->h)
			dispatch("resizewin,%+d,%+d client,%d", w->w - n->w, w->h - n->h,
					 w->cur);
		if ((n = refresh(w->cur)) && (n->x != w->x || n->y != w->y))
			dispatch("movewin,%+d,%+d client,%d", w->x - n->x, w->y - n->y,
					 w->cur);
	}
	if (w->global && !global)
		dispatch("toggleglobal client,%d", w->cur);
	if (w->overlay && !overlay)
		dispatch("toggleoverlay client,%d", w->cur);
	if (w->minimized)
		dispatch("minimized client,%d", w->cur);
}

/* A different screen: keep the proportions. */
static void adapt(State *s) {
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		Mon *old = find_mon(s, w->monitor), *m = find_mon(live, w->monitor);
		if (!old || old->w <= 0 || old->h <= 0)
			continue;
		for (int k = 0; !m && k < live->nmon; k++)
			if (live->mon[k].focused)
				m = &live->mon[k];
		if (!m || (m->x == old->x && m->y == old->y && m->w == old->w &&
				   m->h == old->h))
			continue;
		w->x = m->x + (int)((long long)(w->x - old->x) * m->w / old->w);
		w->y = m->y + (int)((long long)(w->y - old->y) * m->h / old->h);
		w->w = (int)((long long)w->w * m->w / old->w);
		w->h = (int)((long long)w->h * m->h / old->h);
	}
}

/* The windows of a tag in tiling order, returns how many. */
static int tiled_on(State *s, const char *mon, int tag, Win **set) {
	int n = 0;
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		if (w->kind && tiled(w) && first_tag(w->tags) == tag &&
			!strcmp(w->monitor, mon))
			set[n++] = w;
	}
	return n;
}

/* The window that had the focus last on a tag. */
static const Win *front(const State *s, const char *mon, int tag) {
	const Win *best = NULL;
	for (int i = 0; i < s->nwin; i++) {
		const Win *w = &s->win[i];
		if (w->kind && w->rank && !w->minimized && w->group_of < 0 &&
			first_tag(w->tags) == tag && !strcmp(w->monitor, mon) &&
			(!best || w->rank > best->rank))
			best = w;
	}
	return best;
}

/* On a tag that stays in the background a new window goes in front of the
 * others but does not get the focus. So to give it to the right one, first open
 * that window and those behind it, raise it, then open the ones before it one
 * by one. Nobody sees that these open a moment later.
 * Returns 0 to open it now, 1 to wait for a terminal, 2 for an application. */
static int must_wait(State *s, const Win *w, long start) {
	Win *set[MAX_WIN];
	const Mon *m = find_mon(s, w->monitor);
	int tag = first_tag(w->tags), n = tiled_on(s, w->monitor, tag, set);
	const Win *f = front(s, w->monitor, tag);
	int at = 0, k = 0, wait = 0;
	bool base = false;
	if (!background || !m || m->active & w->tags || !tiled(w) ||
		now_ms() - start > ORDER_MS)
		return 0;
	while (at < n && set[at] != w)
		at++;
	while (k < n && set[k] != f)
		k++;
	for (int i = 0; i < s->nwin; i++)
		base = base || (s->win[i].kind && tiled(&s->win[i]) &&
						on_screen(s->mon, s->nmon, &s->win[i]));
	/* raising is not possible, so at least get the order right */
	if (k == n || !base)
		k = n - 1;
	if (at >= k)
		return 0;
	for (int i = at + 1; i < n; i++)
		if (!set[i]->cur && wait < 2)
			wait = set[i]->kind == 'a' || set[i]->held ? 2 : 1;
	/* the last one to open before this one was the window with the focus */
	if (!wait && at == k - 1 && k < n - 1 && !raise_hidden(set + k, n - k))
		wait = 2;
	return wait;
}

static void start_terminals(State *s, long start) {
	for (int i = s->nwin - 1; i >= 0; i--) {
		Win *w = &s->win[i];
		if (w->kind != 't' || w->cur || w->child)
			continue;
		int wait = must_wait(s, w, start);
		w->held = wait == 2;
		if (wait)
			continue;
		w->child = launch_terminal(w);
		if (w->child < 0)
			w->kind = 0;
		w->started = now_ms();
	}
}

/* Looks up how to start the applications, before rules are made for them. */
static void find_apps(State *s) {
	napp = 0;
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		bool known = w->kind != 'a' || w->cur;
		for (int a = 0; a < napp; a++)
			known = known || !strcmp(app[a].name, w->appid);
		if (known)
			continue;
		app[napp].name = w->appid;
		app[napp].command = NULL;
		app[napp].ruled = false;
		app[napp].seen = 0;
		app[napp].changed = 0;
		for (int c = 0; c < conf.ncommand; c++)
			if (!strcmp(conf.app[c], w->appid))
				app[napp].command = conf.command[c];
		if (app[napp].command ||
			find_exec(w->appid, app[napp].exec, sizeof(app[napp].exec))) {
			napp++;
			continue;
		}
		say("cannot tell how to start \"%s\", add a command= line for it",
			w->appid);
		for (int j = s->nwin - 1; j >= i; j--)
			if (s->win[j].kind == 'a' && !s->win[j].cur &&
				!strcmp(s->win[j].appid, w->appid))
				s->win[j].kind = 0;
	}
}

static void start_windows(State *s, long start) {
	for (int a = 0; a < napp; a++) {
		char *argv[64] = {"sh", "-c", (char *)app[a].command, NULL};
		if (app[a].command || split_exec(app[a].exec, argv, 64) > 0)
			launch(argv);
	}
	start_terminals(s, start);
}

static int missing(const State *s, const char *appid) {
	int n = 0;
	for (int i = 0; i < s->nwin; i++)
		n += s->win[i].kind == 'a' && !s->win[i].cur &&
			 !strcmp(s->win[i].appid, appid);
	return n;
}

/* Matches the windows that are open now with the saved ones. Those that will
 * not come are given up, so nothing waits for them. */
static void match_windows(State *s, long start) {
	long now = now_ms();
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		if (w->kind != 't' || w->child <= 0)
			continue;
		for (int k = 0; k < live->nwin; k++)
			if (live->win[k].pid == w->child) {
				w->cur = live->win[k].id;
				if (!strcmp(live->win[k].title, w->token))
					plain_title(w->child);
			}
		if (!w->cur && now - w->started > TERM_WAIT_MS)
			w->kind = 0;
	}
	start_terminals(s, start);
	for (int a = 0; a < napp; a++) {
		int open = 0;
		for (int k = 0; k < live->nwin; k++)
			open += !strcmp(live->win[k].appid, app[a].name);
		if (open != app[a].seen) {
			app[a].seen = open;
			app[a].changed = now;
		}
		long quiet = app[a].changed ? now - app[a].changed : 0;
		claim(s, app[a].name,
			  count_app(s, app[a].name) == 1 || quiet > APP_TITLE_MS);
		send_away(s, app[a].name);
		if (quiet > APP_GIVE_UP_MS || now - start > APP_WAIT_MS)
			for (int i = 0; i < s->nwin; i++)
				if (s->win[i].kind == 'a' && !s->win[i].cur &&
					!strcmp(s->win[i].appid, app[a].name))
					s->win[i].kind = 0;
	}
}

static bool tag_complete(const State *s, const char *mon, int tag) {
	for (int i = 0; i < s->nwin; i++) {
		const Win *w = &s->win[i];
		/* a floating one makes no difference for the tiling */
		if (w->kind && !w->cur && tiled(w) && first_tag(w->tags) == tag &&
			!strcmp(w->monitor, mon))
			return false;
	}
	return true;
}

/* Shows the given tags again, the monitor that had the focus last. */
static void show_tags(const Mon *mon, int nmon) {
	char text[128];
	for (int pass = 0; pass < 2; pass++)
		for (int i = 0; i < nmon; i++) {
			if (mon[i].focused != (pass == 1) || !safe_name(mon[i].name) ||
				!read_monitors(live, false))
				continue;
			Mon *m = find_mon(live, mon[i].name);
			if (!m)
				continue;
			bool other = mon[i].active && m->active != mon[i].active;
			if (!m->focused && (other || pass == 1))
				dispatch("focusmon,^%s$", m->name);
			if (other)
				dispatch("view,%s",
						 tag_text(mon[i].active, text, sizeof(text)));
		}
}

/* The window an application most likely opens first: not a dialog. */
static const Win *main_window(const State *s, const char *appid) {
	const Win *best = NULL;
	for (int i = 0; i < s->nwin; i++) {
		const Win *w = &s->win[i];
		if (w->kind == 'a' && !strcmp(w->appid, appid) &&
			(!best || (best->floating && !w->floating)))
			best = w;
	}
	return best;
}

/* One-time rules, so windows open in the right place instead of moving there,
 * and the size of the master area for each tag. mango reads them from a file
 * into the running config; its own config file is not touched. */
static bool add_rules(State *s) {
	char path[PATH_MAX], tags[128];
	const char *run = getenv("XDG_RUNTIME_DIR");
	if (!run || strpbrk(run, ", \t\n"))
		return false;
	snprintf(path, sizeof(path), "%.3000s/mango-session-XXXXXX.conf", run);
	int fd = mkostemps(path, 5, O_CLOEXEC), rules = 0;
	FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
	if (!f) {
		if (fd >= 0) {
			close(fd);
			unlink(path);
		}
		return false;
	}
	for (int i = 0; i < s->nmon; i++)
		for (int t = 1; t <= MAX_TAG; t++) {
			Win *set[MAX_WIN];
			const char *layout = s->mon[i].layout[t];
			bool vertical = strstr(layout, "vert");
			int n = tiled_on(s, s->mon[i].name, t, set);
			if (n < 2 || !is_tile(layout) || !safe_name(s->mon[i].name))
				continue;
			int count = masters(set, n, vertical);
			double factor = master_factor(set, n, count, vertical,
										  find_mon(live, s->mon[i].name));
			if (!(factor > 0))
				continue;
			fprintf(f,
					"tag_rule=id:%d,monitor_name:^%s$,master_count:%d,"
					"master_factor:%.5f\n",
					t, s->mon[i].name, count, factor);
			rules++;
		}
	for (int i = 0; i < s->nwin; i++) {
		const Win *w = &s->win[i];
		if (!w->kind || w->cur)
			continue;
		if (w->kind == 't') {
			fprintf(f, "window_rule_once=title:^%s$", w->token);
		} else if (safe_name(w->appid) && w == main_window(s, w->appid)) {
			fprintf(f, "window_rule_once=app_id:^%s$", w->appid);
			for (int a = 0; a < napp; a++)
				app[a].ruled = app[a].ruled || !strcmp(app[a].name, w->appid);
		} else {
			continue;
		}
		if (w->tags)
			fprintf(f, ",tags:%s", tag_text(w->tags, tags, sizeof(tags)));
		if (safe_name(w->monitor) && find_mon(live, w->monitor))
			fprintf(f, ",monitor:^%s$", w->monitor);
		if (w->floating && w->w > 0 && w->h > 0)
			fprintf(f, ",is_floating:1,width:%d,height:%d", w->w, w->h);
		if (w->prop > 0)
			fprintf(f, ",scroller_proportion:%.6f", w->prop);
		fputs(",is_open_silent:1\n", f);
		rules++;
	}
	bool ok = fclose(f) == 0;
	if (ok && rules)
		ok = dispatch("setoption,source,%s", path);
	unlink(path);
	return ok;
}

/* Layouts can only be set on the tag that is shown. Right after login the tags
 * are empty, so doing it before any window opens is not visible. */
static void set_layouts(State *s) {
	Mon now[MAX_MON];
	if (!read_monitors(live, true))
		return;
	int nmon = live->nmon;
	memcpy(now, live->mon, sizeof(now));
	for (int i = 0; i < nmon; i++) {
		const Mon *saved = find_mon(s, now[i].name);
		if (!saved || !safe_name(now[i].name))
			continue;
		for (int t = 1; t <= MAX_TAG; t++) {
			const char *want = saved->layout[t];
			if (saved->active & 1u << (t - 1) && strstr(want, "scroller"))
				want = "tile"; /* until shown_layouts() */
			if (safe_name(want) && now[i].layout[t][0] &&
				strcmp(want, now[i].layout[t])) {
				go_to(now[i].name, t);
				dispatch("setlayout,%s", want);
			}
		}
	}
	show_tags(s->mon, s->nmon);
}

/* Arranges the tags whose windows are all there, then shows what was shown
 * before and gives the focus back. */
static void arrange_ready(State *s, bool done[MAX_MON][MAX_TAG + 1],
						  const Mon *back, int nback, int focus, bool late) {
	bool ready[MAX_MON][MAX_TAG + 1] = {0}, group[MAX_MON][MAX_TAG + 1] = {0};
	Mon now[MAX_MON];
	int nmon;
	if (!read_windows(live) || !read_monitors(live, true))
		return;
	nmon = live->nmon;
	memcpy(now, live->mon, sizeof(now));
	for (int i = 0; i < s->nmon; i++) {
		Mon *m = find_mon(live, s->mon[i].name);
		for (int t = 1; t <= MAX_TAG; t++) {
			if (done[i][t] || !tag_complete(s, s->mon[i].name, t))
				continue;
			done[i][t] = true;
			ready[i][t] = m && safe_name(m->name) &&
						  (!late || m->active == 1u << (t - 1));
		}
	}
	/* groups, then dwindle, then the rest: the first two park windows on other
	 * tags for a moment */
	for (int pass = 0; pass < 3; pass++)
		for (int i = 0; i < s->nmon; i++)
			for (int t = 1; t <= MAX_TAG; t++) {
				const Mon *saved = &s->mon[i], *m = NULL;
				if (!ready[i][t])
					continue;
				for (int k = 0; k < nmon; k++)
					if (!strcmp(now[k].name, saved->name))
						m = &now[k];
				if (pass && !strcmp(saved->layout[t], "dwindle") == (pass == 1))
					arrange_tag(s, saved, m, t, group[i][t]);
				for (int k = 0; !pass && k < s->nwin; k++)
					if (s->win[k].group_shown && s->win[k].cur &&
						first_tag(s->win[k].tags) == t &&
						!strcmp(s->win[k].monitor, saved->name)) {
						join_group(s, &s->win[k], saved, t);
						group[i][t] = true;
					}
			}
	show_tags(back, nback);
	for (int i = 0; !focus && i < nback; i++) {
		const Win *w = front(s, back[i].name, first_tag(back[i].active));
		if (back[i].focused && w)
			focus = w->cur;
	}
	if (focus)
		dispatch("focusid client,%d", focus);
}

/* While windows open, a scroller tag in view would make mango put the new ones
 * of all other tags in the wrong place, so that layout is set at the end. */
static void shown_layouts(State *s) {
	Mon now[MAX_MON];
	int nmon;
	if (!read_monitors(live, true))
		return;
	nmon = live->nmon;
	memcpy(now, live->mon, sizeof(now));
	for (int i = 0; i < nmon; i++) {
		const Mon *saved = find_mon(s, now[i].name);
		int t = first_tag(now[i].active);
		if (saved && t && saved->active == now[i].active &&
			safe_name(now[i].name) && safe_name(saved->layout[t]) &&
			strcmp(saved->layout[t], now[i].layout[t])) {
			go_to(now[i].name, t);
			dispatch("setlayout,%s", saved->layout[t]);
		}
	}
}

/* The rule for an application that never opened would still apply when the user
 * opens it hours later. mango cannot drop a rule, but any window with that name
 * uses it up. */
static void use_up_rules(void) {
	for (int a = 0; a < napp; a++) {
		if (!app[a].ruled || app[a].changed)
			continue;
		char *argv[] = {"foot", "-a", (char *)app[a].name, "sleep", "5", NULL};
		pid_t pid = launch(argv);
		bool open = pid <= 0;
		for (int i = 0; !open && i < 100 && !mango_gone(20); i++)
			for (int k = 0; read_windows(live) && k < live->nwin; k++)
				open = open || live->win[k].pid == pid;
		if (pid > 0) {
			kill(pid, SIGTERM);
			for (int i = 0; i < 50 && waitpid(pid, NULL, WNOHANG) == 0; i++)
				sleep_ms(20);
		}
	}
}

static int restore(State *s, bool fresh) {
	bool done[MAX_MON][MAX_TAG + 1] = {0}, placed[MAX_WIN] = {0}, first = true;
	int wanted = s->nwin, opened = 0, total = 0, focus = 0, nback = 0;
	Mon back[MAX_MON];
	/* right after login there may be no monitor yet */
	while (!read_windows(live) || !read_monitors(live, false))
		if (!fresh || mango_fd < 0 || mango_gone(50))
			return -1;
	long start = now_ms();
	adapt(s);
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		snprintf(w->token, sizeof(w->token), "mango-session-%d-%d",
				 (int)getpid(), i);
		/* a hidden group member still names the tag it was last shown on */
		if (w->group_of >= 0)
			w->tags = s->win[w->group_of].tags;
	}
	for (int i = 0; i < s->nwin; i++)
		if (s->win[i].kind == 'a') {
			claim(s, s->win[i].appid, false);
			claim(s, s->win[i].appid, true);
		}
	/* adding rules resets the layouts of all tags to the user's config, which
	 * only makes no difference right after login */
	find_apps(s);
	background = fresh && add_rules(s);
	if (background)
		set_layouts(s);
	start_windows(s, start);

	do {
		if (!read_windows(live)) {
			if (mango_fd < 0 || mango_gone(100))
				return -1;
			continue;
		}
		bool terminals = true, more = false, arrived = false;
		total = 0;
		match_windows(s, start);
		for (int i = 0; i < s->nwin; i++)
			arrived = arrived || (s->win[i].cur && !placed[i]);
		/* what to go back to: a new window may just have taken the focus */
		for (int i = 0; !arrived && !(first && focus) && i < live->nwin; i++)
			if (live->win[i].focused && !missing(s, live->win[i].appid))
				focus = live->win[i].id;
		if (first || (arrived && read_monitors(live, false))) {
			memcpy(back, first ? s->mon : live->mon, sizeof(back));
			nback = first ? s->nmon : live->nmon;
		}
		for (int i = 0; i < s->nwin; i++) {
			Win *w = &s->win[i];
			total += w->cur != 0;
			terminals = terminals && (w->kind != 't' || w->cur || w->held);
			more = more || (w->kind && !w->cur);
			if (w->cur && !placed[i]) {
				placed[i] = true;
				place(w);
				if (w->focused && !w->minimized &&
					(first || on_screen(back, nback, w)))
					focus = w->cur;
			}
		}
		if (terminals && (first || total != opened || !more)) {
			arrange_ready(s, done, back, nback, focus,
						  !first && now_ms() - start > LATE_MS);
			if (first)
				shown_layouts(s);
			if (first && more)
				say("%d of %d windows in place after %ld ms, waiting for the "
					"rest",
					total, wanted, now_ms() - start);
			first = false;
			opened = total;
		}
		reap(s);
		if (!more)
			break;
	} while (!mango_gone(first ? 4 : 20)); /* a slow program is not urgent */
	use_up_rules();
	/* saving goes on from here, with what mango itself does not tell */
	if (!read_windows(live) || !read_monitors(live, false))
		live->nwin = 0;
	for (int i = 0; i < s->nwin; i++) {
		if (!s->win[i].cur)
			s->win[i].kind = 0;
		s->win[i].id = s->win[i].cur;
		s->win[i].focused = false;
		Win *w = &s->win[i];
		const Win *real = by_id(live, w->id);
		w->unseen = background && real && tiled(w) && !w->minimized &&
					(real->x != w->x || real->y != w->y || real->w != w->w ||
					 real->h != w->h) &&
					!in_view(live, w);
		if (w->unseen)
			memcpy(w->fake, (int[4]){real->x, real->y, real->w, real->h},
				   sizeof(w->fake));
	}
	say("brought back %d of %d windows in %ld ms", total, wanted,
		now_ms() - start);
	return total;
}

/* ---------- commands ---------- */

static State *new_state(void) {
	State *s = calloc(1, sizeof(*s));
	if (!s) {
		say("out of memory");
		exit(1);
	}
	return s;
}

static bool save(const State *s, char **last) {
	char *text = state_text(s);
	bool same = text && *last && !strcmp(text, *last);
	bool ok = same || (text && write_private("session.json", text));
	/* one that could not be written has to be tried again */
	if (ok && !same) {
		free(*last);
		*last = text;
	} else {
		free(text);
	}
	return ok;
}

static int watch(State *prev) {
	State *s = new_state();
	char *last = NULL;
	long closed_at = 0;
	bool warned = false;
	while (1) {
		instance_name(s->instance, sizeof(s->instance));
		if (!read_state(s, prev)) {
			if (mango_fd < 0 || mango_gone(POLL_MS))
				break; /* keep what was saved */
			continue;
		}
		bool closed = false;
		for (int i = 0; i < prev->nwin; i++)
			closed =
				closed || (prev->win[i].kind && !by_id(s, prev->win[i].id));
		if (closed && !closed_at)
			closed_at = now_ms();
		if (!closed || now_ms() - closed_at >= CLOSE_DELAY_MS) {
			closed_at = 0;
			bool ok = save(s, &last);
			if (!ok && !warned)
				say("cannot write the session file: %s", strerror(errno));
			warned = !ok;
			State *t = prev;
			prev = s;
			s = t;
		}
		reap(NULL);
		if (mango_gone(POLL_MS))
			break;
	}
	free(last);
	free(s);
	free(prev);
	return 0;
}

/* Counts restores that never finished, so a window that crashes the desktop
 * cannot do so at every login. */
static int unfinished(int set) {
	char path[PATH_MAX], text[16];
	if (!state_path(path, sizeof(path), "restoring"))
		return 0;
	if (set < 0) {
		char *old = access(path, F_OK) == 0 ? read_private(path) : NULL;
		int n = old ? atoi(old) : 0;
		free(old);
		return n;
	}
	snprintf(text, sizeof(text), "%d\n", set);
	if (set)
		write_private("restoring", text);
	else
		unlink(path);
	return set;
}

static int start(const char *file, bool automatic) {
	State *s = new_state();
	char path[PATH_MAX], me[256];
	instance_name(me, sizeof(me));
	if (file ? !copy(path, sizeof(path), file)
			 : !state_path(path, sizeof(path), "session.json")) {
		free(s);
		return 1;
	}
	bool loaded = access(path, F_OK) == 0 && load_state(s, path);
	bool restored = false;
	if (!loaded && (file || !automatic)) {
		say("no usable session in %s", path);
		free(s);
		return 1;
	}
	if (loaded && !file && !strcmp(s->instance, me)) {
		say("these windows are already open, nothing to bring back");
		if (automatic)
			return watch(s);
		free(s);
		return 1;
	}
	if (loaded) {
		int tries = automatic ? unfinished(-1) : 0;
		char *text = file ? NULL : read_private(path);
		if (text)
			write_private("session.prev.json", text);
		free(text);
		if (tries >= 2) {
			say("the last %d restores did not finish, skipping this one. Run "
				"\"mango-session restore <file>\" with session.prev.json to "
				"try again",
				tries);
		} else {
			unfinished(tries + 1);
			restored = restore(s, automatic) >= 0;
			if (!restored) {
				free(s);
				return 1;
			}
		}
		unfinished(0);
	}
	if (!automatic) {
		free(s);
		return 0;
	}
	if (!restored)
		memset(s, 0, sizeof(*s));
	return watch(s);
}

static int show(void) {
	State *s = new_state();
	char path[PATH_MAX], tags[128];
	if (!state_path(path, sizeof(path), "session.json") ||
		!load_state(s, path)) {
		say("no saved session");
		free(s);
		return 1;
	}
	for (int i = 0; i < s->nwin; i++) {
		Win *w = &s->win[i];
		Mon *m = find_mon(s, w->monitor);
		int t = first_tag(w->tags);
		printf("%-10s tag %-4s %-10s %-20s ", w->monitor,
			   tag_text(w->tags, tags, sizeof(tags)),
			   w->minimized				? "minimized"
			   : w->floating			? "floating"
			   : w->group_of >= 0		? "in group"
			   : m && t && t <= MAX_TAG ? m->layout[t]
										: "",
			   w->appid);
		if (w->kind == 't')
			printf("%s%s%s\n", w->cwd[0] ? w->cwd : "~",
				   w->claude[0]	   ? "  claude "
				   : w->program[0] ? "  "
								   : "",
				   w->claude[0] ? w->claude : w->program);
		else
			puts(w->kind ? "started as an application"
						 : "will not be reopened");
	}
	free(s);
	return 0;
}

static int usage(void) {
	fputs("usage: mango-session <command>\n"
		  "  start           bring the last session back, then keep saving "
		  "(for exec_once)\n"
		  "  watch           only keep saving\n"
		  "  save            save once\n"
		  "  restore [file]  bring a saved session back now\n"
		  "  show            list what is saved\n",
		  stderr);
	return 2;
}

int main(int argc, char **argv) {
	const char *cmd = argc > 1 ? argv[1] : "";
	static const char *const known[] = {"start",   "watch", "save",
										"restore", "show",	NULL};
	if (!in_list(cmd, known) || argc > (strcmp(cmd, "restore") ? 2 : 3))
		return usage();
	user_umask = umask(077);
	/* mango gives this to every program it starts; passed on, the first window
	 * to use it would come to the front */
	unsetenv("XDG_ACTIVATION_TOKEN");
	debug = getenv("MANGO_SESSION_DEBUG") != NULL;
	load_conf();
	if (!strcmp(cmd, "show"))
		return show();

	sock_path = getenv("MANGO_INSTANCE_SIGNATURE");
	if (!sock_path || !mango_pid()) {
		say("MANGO_INSTANCE_SIGNATURE is not set, run this inside mango");
		return 1;
	}
	mango_fd = pidfd_open(mango_pid(), 0);
	live = new_state();

	int ret;
	if (!strcmp(cmd, "save")) {
		State *s = new_state(), *prev = new_state();
		char path[PATH_MAX], *last = NULL;
		instance_name(s->instance, sizeof(s->instance));
		if (state_path(path, sizeof(path), "session.json") &&
			access(path, F_OK) == 0)
			load_state(prev, path);
		if (strcmp(prev->instance, s->instance))
			prev->nwin = 0;
		ret = read_state(s, prev) && save(s, &last) ? 0 : 1;
		if (ret)
			say("could not save the session");
		free(last);
		free(prev);
		free(s);
		free(live);
		return ret;
	}

	/* two of these would fight over the same file and windows */
	const char *run = getenv("XDG_RUNTIME_DIR");
	char lock[PATH_MAX];
	snprintf(lock, sizeof(lock), "%.3000s/mango-session.lock",
			 run ? run : "/tmp");
	int fd = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	/* one left over from a session that just ended needs a moment to leave */
	bool alone = !strcmp(cmd, "restore");
	for (int i = 0; fd >= 0 && !alone && i < 40; i++) {
		alone = flock(fd, LOCK_EX | LOCK_NB) == 0;
		if (!alone)
			sleep_ms(50);
	}
	if (fd < 0) {
		say("cannot create %s: %s", lock, strerror(errno));
		return 1;
	}
	if (!alone) {
		say("already running");
		return 1;
	}
	if (!strcmp(cmd, "watch")) {
		State *s = new_state();
		char path[PATH_MAX], me[256];
		instance_name(me, sizeof(me));
		if (state_path(path, sizeof(path), "session.json") &&
			access(path, F_OK) == 0)
			load_state(s, path);
		if (strcmp(s->instance, me))
			s->nwin = 0;
		ret = watch(s);
	} else {
		ret = start(argc > 2 ? argv[2] : NULL, !strcmp(cmd, "start"));
	}
	free(live);
	return ret;
}
