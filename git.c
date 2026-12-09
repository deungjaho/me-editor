#include <sys/queue.h>
#include <sys/wait.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "def.h"
#include "syntax.h"

#define GIT_HASH_MAX_LEN	64
#define GIT_HISTORY_MAX		200
#define HISTORY_CACHE_SIZE	16

struct git_actor {
	char	 name[128];
	char	 mail[128];
};

struct blame_info {
	char			 hash[GIT_HASH_MAX_LEN + 1];
	char			 filename[NFILEN];
	struct git_actor	 author;
	char			 summary[256];
	char			 tz[8];
	long			 epoch;
	long			 orig_line;
	int			 have_author;
	int			 have_summary;
	int			 have_time;
	int			 have_filename;
};

struct line_history {
	int			 count;
	int			 truncated;
	int			 have_last;
	int			 have_prev;
	int			 have_first;
	struct git_actor	 last;
	struct git_actor	 prev;
	struct git_actor	 first;
};

struct toplevel_ctx {
	char	*buf;
	size_t	 len;
	int	 found;
};

struct history_cache_entry {
	char			 hash[GIT_HASH_MAX_LEN + 1];
	char			 filename[NFILEN];
	long			 orig_line;
	int			 valid;
	struct line_history	 lh;
};

static char				 cached_cwd[NFILEN];
static char				 cached_toplevel[NFILEN];
static struct history_cache_entry	 history_cache[HISTORY_CACHE_SIZE];
static int				 history_cache_next = 0;

static int	 hash_prefix_len(const char *);
static int	 zero_hash(const char *);
static void	 trim_newline(char *);
static void	 copy_mail(char *, size_t, const char *);
static int	 same_actor(const struct git_actor *, const struct git_actor *);
static void	 format_author_date(long, const char *, char *, size_t);
static int	 parse_blame_cb(FILE *, void *, char *, size_t);
static int	 parse_toplevel_cb(FILE *, void *, char *, size_t);
static int	 parse_history_cb(FILE *, void *, char *, size_t);
static int	 make_contents_file(struct buffer *, char *, size_t);
static int	 run_git_pipe(char *const [],
		     int (*)(FILE *, void *, char *, size_t), void *,
		     char *, size_t);
static int	 run_git_blame(const char *, const char *, const char *,
		     const char *, struct blame_info *, char *, size_t);
static int	 get_git_toplevel(const char *, char *, size_t);
static int	 run_git_history(const char *, long, const char *, const char *,
		     struct line_history *);

static int
hash_prefix_len(const char *line)
{
	int len;

	len = 0;
	while (len < GIT_HASH_MAX_LEN + 1 &&
	    isxdigit((unsigned char)line[len]))
		len++;
	if ((len != 40 && len != 64) || line[len] != ' ')
		return (0);
	return (len);
}

static int
zero_hash(const char *hash)
{
	int i, len;

	len = strlen(hash);
	if (len != 40 && len != 64)
		return (FALSE);
	for (i = 0; i < len; i++)
		if (hash[i] != '0')
			return (FALSE);
	return (TRUE);
}

static void
trim_newline(char *line)
{
	size_t len;

	len = strlen(line);
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		line[--len] = '\0';
}

static void
copy_mail(char *dst, size_t dstlen, const char *src)
{
	size_t len;

	if (src[0] == '<')
		src++;
	(void)strlcpy(dst, src, dstlen);
	len = strlen(dst);
	if (len > 0 && dst[len - 1] == '>')
		dst[len - 1] = '\0';
}

static int
same_actor(const struct git_actor *a, const struct git_actor *b)
{
	if (a->mail[0] != '\0' && b->mail[0] != '\0')
		return (strcasecmp(a->mail, b->mail) == 0);
	return (strcmp(a->name, b->name) == 0);
}

static void
format_author_date(long epoch, const char *tz, char *buf, size_t len)
{
	static const char *const wdays[] = {
		"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
	};
	static const char *const months[] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun",
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
	};
	struct tm	*tm;
	time_t		 when;
	int		 zone, offset;

	when = (time_t)epoch;
	offset = 0;
	if (strlen(tz) >= 5 && (tz[0] == '+' || tz[0] == '-')) {
		zone = atoi(tz + 1);
		offset = (zone / 100) * 3600 + (zone % 100) * 60;
		if (tz[0] == '-')
			offset = -offset;
	}
	when += offset;
	if ((tm = gmtime(&when)) == NULL ||
	    tm->tm_wday < 0 || tm->tm_wday > 6 ||
	    tm->tm_mon < 0 || tm->tm_mon > 11 ||
	    snprintf(buf, len, "%s %s %d %02d:%02d:%02d",
	    wdays[tm->tm_wday], months[tm->tm_mon], tm->tm_mday,
	    tm->tm_hour, tm->tm_min, tm->tm_sec) >= (int)len)
		(void)strlcpy(buf, "--- --- - --:--:--", len);
}

static int
parse_blame_cb(FILE *fp, void *ctx, char *err, size_t errlen)
{
	struct blame_info	*bi = ctx;
	char			 line[1024];
	int			 hashlen, seen_hash;

	seen_hash = FALSE;
	while (fgets(line, sizeof(line), fp) != NULL) {
		trim_newline(line);
		if (!seen_hash) {
			if ((hashlen = hash_prefix_len(line)) != 0) {
				memcpy(bi->hash, line, hashlen);
				bi->hash[hashlen] = '\0';
				bi->orig_line = strtol(line + hashlen + 1,
				    NULL, 10);
				seen_hash = TRUE;
			} else if (err[0] == '\0' && line[0] != '\0')
				(void)strlcpy(err, line, errlen);
			continue;
		}
		if (strncmp(line, "author ", 7) == 0) {
			(void)strlcpy(bi->author.name, line + 7,
			    sizeof(bi->author.name));
			bi->have_author = TRUE;
		} else if (strncmp(line, "author-mail ", 12) == 0) {
			copy_mail(bi->author.mail, sizeof(bi->author.mail),
			    line + 12);
		} else if (strncmp(line, "author-time ", 12) == 0) {
			bi->epoch = strtol(line + 12, NULL, 10);
			bi->have_time = TRUE;
		} else if (strncmp(line, "author-tz ", 10) == 0)
			(void)strlcpy(bi->tz, line + 10, sizeof(bi->tz));
		else if (strncmp(line, "summary ", 8) == 0) {
			(void)strlcpy(bi->summary, line + 8,
			    sizeof(bi->summary));
			bi->have_summary = TRUE;
		} else if (strncmp(line, "filename ", 9) == 0) {
			(void)strlcpy(bi->filename, line + 9,
			    sizeof(bi->filename));
			bi->have_filename = TRUE;
		}
	}

	if (!seen_hash) {
		if (err[0] == '\0')
			(void)strlcpy(err, "git blame produced no output",
			    errlen);
		return (FALSE);
	}
	if (!bi->have_author || !bi->have_summary || !bi->have_time) {
		(void)strlcpy(err, "unable to parse git blame output", errlen);
		return (FALSE);
	}
	return (TRUE);
}

static int
parse_toplevel_cb(FILE *fp, void *ctx, char *err, size_t errlen)
{
	struct toplevel_ctx	*tc = ctx;
	char			 line[NFILEN];

	while (fgets(line, sizeof(line), fp) != NULL) {
		trim_newline(line);
		if (line[0] == '\0')
			continue;
		if (!tc->found) {
			if (strlcpy(tc->buf, line, tc->len) < tc->len)
				tc->found = TRUE;
		}
	}
	return (tc->found);
}

static int
parse_history_cb(FILE *fp, void *ctx, char *err, size_t errlen)
{
	struct line_history	*lh = ctx;
	struct git_actor	 actor;
	char			 line[512], *sep;

	while (fgets(line, sizeof(line), fp) != NULL) {
		trim_newline(line);
		if (line[0] == '\0')
			continue;
		if (lh->count >= GIT_HISTORY_MAX) {
			lh->truncated = TRUE;
			continue;
		}
		memset(&actor, 0, sizeof(actor));
		sep = strchr(line, '\t');
		if (sep != NULL) {
			*sep = '\0';
			copy_mail(actor.mail, sizeof(actor.mail), line);
			(void)strlcpy(actor.name, sep + 1, sizeof(actor.name));
		} else
			copy_mail(actor.mail, sizeof(actor.mail), line);

		if (lh->count == 0) {
			lh->last = actor;
			lh->have_last = TRUE;
		} else if (lh->count == 1) {
			lh->first = actor;
			lh->have_first = TRUE;
		} else if (lh->count == 2) {
			lh->prev = lh->first;
			lh->have_prev = TRUE;
			lh->first = actor;
		} else
			lh->first = actor;
		lh->count++;
	}
	return (lh->count > 0);
}

static int
make_contents_file(struct buffer *bp, char *path, size_t plen)
{
	struct line	*lp, *lpend;
	FILE		*fp;
	int		 fd, ok;

	if (strlcpy(path, "/tmp/me-git-blame.XXXXXX", plen) >= plen)
		return (FALSE);
	if ((fd = mkstemp(path)) == -1)
		return (FALSE);
	if ((fp = fdopen(fd, "wb")) == NULL) {
		close(fd);
		unlink(path);
		return (FALSE);
	}

	ok = TRUE;
	lpend = bp->b_headp;
	for (lp = lforw(lpend); lp != lpend; lp = lforw(lp)) {
		if (fwrite(ltext(lp), 1, llength(lp), fp) !=
		    (size_t)llength(lp)) {
			ok = FALSE;
			break;
		}
		if (lforw(lp) != lpend && putc(*bp->b_nlchr, fp) == EOF) {
			ok = FALSE;
			break;
		}
	}
	if (fclose(fp) != 0)
		ok = FALSE;
	if (!ok)
		unlink(path);
	return (ok);
}

static int
run_git_pipe(char *const argv[],
    int (*parse_fn)(FILE *, void *, char *, size_t), void *ctx,
    char *err, size_t errlen)
{
	FILE	*fp;
	pid_t	 pid, wpid;
	int	 fds[2], status, ok;

	err[0] = '\0';
	if (pipe(fds) == -1) {
		(void)strlcpy(err, "can't create pipe", errlen);
		return (FALSE);
	}
	if ((pid = fork()) == -1) {
		(void)strlcpy(err, "can't fork", errlen);
		close(fds[0]);
		close(fds[1]);
		return (FALSE);
	}
	if (pid == 0) {
		close(fds[0]);
		if (dup2(fds[1], STDOUT_FILENO) == -1 ||
		    dup2(fds[1], STDERR_FILENO) == -1)
			_exit(1);
		if (fds[1] > STDERR_FILENO)
			close(fds[1]);
		execvp("git", argv);
		dprintf(STDERR_FILENO, "can't execute git: %s\n",
		    strerror(errno));
		_exit(127);
	}

	close(fds[1]);
	if ((fp = fdopen(fds[0], "r")) == NULL) {
		close(fds[0]);
		(void)strlcpy(err, "can't read git output", errlen);
		while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
			;
		return (FALSE);
	}
	ok = parse_fn(fp, ctx, err, errlen);
	fclose(fp);
	do {
		wpid = waitpid(pid, &status, 0);
	} while (wpid == -1 && errno == EINTR);
	if (wpid == -1) {
		(void)strlcpy(err, "can't wait for git", errlen);
		return (FALSE);
	}
	if (!ok)
		return (FALSE);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		if (err[0] == '\0')
			(void)strlcpy(err, "git command failed", errlen);
		return (FALSE);
	}
	return (TRUE);
}

static int
run_git_blame(const char *cwd, const char *range, const char *contentfile,
    const char *fname, struct blame_info *bi, char *err, size_t errlen)
{
	char *const argv[] = {
		"git", "-c", "core.quotepath=false", "-C", (char *)cwd,
		"blame", "--line-porcelain", "-L", (char *)range,
		"--contents", (char *)contentfile, "--", (char *)fname, NULL
	};

	return (run_git_pipe(argv, parse_blame_cb, bi, err, errlen));
}

static int
get_git_toplevel(const char *cwd, char *toplevel, size_t len)
{
	struct toplevel_ctx	 tc;
	char			 err[128];
	char *const		 argv[] = {
		"git", "-C", (char *)cwd, "rev-parse", "--show-toplevel", NULL
	};

	if (cached_toplevel[0] != '\0' && strcmp(cached_cwd, cwd) == 0)
		return (strlcpy(toplevel, cached_toplevel, len) < len);

	tc.buf = toplevel;
	tc.len = len;
	tc.found = FALSE;
	if (!run_git_pipe(argv, parse_toplevel_cb, &tc, err, sizeof(err)))
		return (FALSE);

	if (strlcpy(cached_cwd, cwd, sizeof(cached_cwd)) < sizeof(cached_cwd) &&
	    strlcpy(cached_toplevel, toplevel, sizeof(cached_toplevel)) <
	    sizeof(cached_toplevel))
		;
	else
		cached_toplevel[0] = '\0';
	return (TRUE);
}

static int
run_git_history(const char *toplevel, long orig_line, const char *filename,
    const char *hash, struct line_history *lh)
{
	char		 err[128], limit[16], lspec[NFILEN + 32];
	int		 i;
	char *const	 argv[] = {
		"git", "-c", "core.quotepath=false", "-C", (char *)toplevel,
		"log", "-n", limit, "-L", lspec, (char *)hash,
		"--no-patch", "--format=%aE\t%aN", NULL
	};

	for (i = 0; i < HISTORY_CACHE_SIZE; i++) {
		if (history_cache[i].valid &&
		    history_cache[i].orig_line == orig_line &&
		    strcmp(history_cache[i].hash, hash) == 0 &&
		    strcmp(history_cache[i].filename, filename) == 0) {
			*lh = history_cache[i].lh;
			return (TRUE);
		}
	}

	(void)snprintf(limit, sizeof(limit), "%d", GIT_HISTORY_MAX + 1);
	if (snprintf(lspec, sizeof(lspec), "%ld,%ld:%s", orig_line, orig_line,
	    filename) >= (int)sizeof(lspec))
		return (FALSE);
	if (!run_git_pipe(argv, parse_history_cb, lh, err, sizeof(err)))
		return (FALSE);

	if (strlcpy(history_cache[history_cache_next].hash, hash,
	    sizeof(history_cache[0].hash)) < sizeof(history_cache[0].hash) &&
	    strlcpy(history_cache[history_cache_next].filename, filename,
	    sizeof(history_cache[0].filename)) <
	    sizeof(history_cache[0].filename)) {
		history_cache[history_cache_next].orig_line = orig_line;
		history_cache[history_cache_next].lh = *lh;
		history_cache[history_cache_next].valid = TRUE;
		history_cache_next =
		    (history_cache_next + 1) % HISTORY_CACHE_SIZE;
	}
	return (TRUE);
}

int
git_blame_line(int f, int n)
{
	struct blame_info	 bi;
	struct line_history	 lh;
	const struct git_actor	*ref;
	char			 contentfile[64], count_buf[32], date[24];
	char			 err[256], range[32], shorthash[8];
	char			 toplevel[NFILEN];
	const char		*cwd, *author_name, *hist_nl = "";
	const char		*prev_lbl = "", *prev_val = "";
	const char		*first_lbl = "", *first_val = "";
	int			 author_col = SCOLOR_DEFAULT;
	int			 prev_col = SCOLOR_DEFAULT;
	int			 first_col = SCOLOR_DEFAULT;
	int			 same_first, same_prev, ret;

	if (curbp->b_fname[0] == '\0') {
		dobeep();
		ewprintf("Buffer has no file");
		return (FALSE);
	}
	if (curwp->w_dotline < 1) {
		dobeep();
		ewprintf("Invalid line number");
		return (FALSE);
	}
	if (snprintf(range, sizeof(range), "%d,%d", curwp->w_dotline,
	    curwp->w_dotline) >= (int)sizeof(range))
		return (FALSE);

	memset(&bi, 0, sizeof(bi));
	(void)strlcpy(bi.tz, "+0000", sizeof(bi.tz));
	if (!make_contents_file(curbp, contentfile, sizeof(contentfile))) {
		dobeep();
		ewprintf("Can't create temporary buffer contents");
		return (FALSE);
	}

	cwd = curbp->b_cwd[0] != '\0' ? curbp->b_cwd : ".";
	ret = run_git_blame(cwd, range, contentfile, curbp->b_fname,
	    &bi, err, sizeof(err));
	unlink(contentfile);
	if (!ret) {
		dobeep();
		ewprintf("%s", err);
		return (FALSE);
	}

	if (zero_hash(bi.hash)) {
		struct echo_seg segs[] = {
			{ SCOLOR_CONTROL, "uncommitted" },
			{ SCOLOR_DEFAULT, "  " },
			{ SCOLOR_TYPE,    "0000000" },
			{ SCOLOR_DEFAULT, "  " },
			{ SCOLOR_STRING,  "--- --- - --:--:--" },
			{ SCOLOR_DEFAULT, "  Not committed yet" },
		};

		return (ewputsegs_panel(segs, sizeof(segs) / sizeof(segs[0])));
	}

	memset(&lh, 0, sizeof(lh));
	if (bi.have_filename && bi.orig_line > 0 &&
	    get_git_toplevel(cwd, toplevel, sizeof(toplevel)))
		(void)run_git_history(toplevel, bi.orig_line, bi.filename,
		    bi.hash, &lh);

	author_name = (lh.have_last && lh.last.name[0] != '\0') ?
	    lh.last.name : bi.author.name;
	ref = lh.have_last ? &lh.last : &bi.author;

	if (lh.count <= 0) {
		count_buf[0] = '\0';
	} else if (lh.count == 1) {
		(void)strlcpy(count_buf, "  #1", sizeof(count_buf));
		author_col = SCOLOR_COMMENT;
	} else if (lh.count == 2) {
		same_first = same_actor(ref, &lh.first);
		(void)strlcpy(count_buf, "  #2", sizeof(count_buf));
		hist_nl = "\n";
		first_lbl = "first: ";
		first_val = same_first ? "same" : "diff";
		first_col = same_first ? SCOLOR_COMMENT : SCOLOR_CONTROL;
		author_col = same_first ? SCOLOR_COMMENT : SCOLOR_TYPE;
	} else {
		same_first = same_actor(ref, &lh.first);
		same_prev = same_actor(ref, &lh.prev);
		(void)snprintf(count_buf, sizeof(count_buf),
		    lh.truncated ? "  #%d+" : "  #%d", lh.count);
		hist_nl = "\n";

		if (!same_prev && !same_first &&
		    same_actor(&lh.first, &lh.prev)) {
			prev_lbl = "prev = first: ";
			prev_val = "diff";
			prev_col = SCOLOR_TYPE;
			author_col = SCOLOR_TYPE;
		} else {
			prev_lbl = "prev: ";
			prev_val = same_prev ? "same" : "diff";
			prev_col = same_prev ? SCOLOR_COMMENT : SCOLOR_CONTROL;

			first_lbl = "  first: ";
			first_val = same_first ? "same" : "diff";
			first_col = same_first ?
			    SCOLOR_COMMENT : SCOLOR_CONTROL;

			if (same_prev && same_first)
				author_col = SCOLOR_COMMENT;
			else if (same_prev || same_first)
				author_col = SCOLOR_STRING;
			else
				author_col = SCOLOR_CONTROL;
		}
	}

	format_author_date(bi.epoch, bi.tz, date, sizeof(date));
	memcpy(shorthash, bi.hash, 7);
	shorthash[7] = '\0';

	{
		struct echo_seg segs[] = {
			{ author_col,     author_name },
			{ SCOLOR_DEFAULT, "  " },
			{ SCOLOR_TYPE,    shorthash },
			{ SCOLOR_DEFAULT, "  " },
			{ SCOLOR_STRING,  date },
			{ author_col,     count_buf },
			{ SCOLOR_DEFAULT, hist_nl },
			{ SCOLOR_DEFAULT, prev_lbl },
			{ prev_col,       prev_val },
			{ SCOLOR_DEFAULT, first_lbl },
			{ first_col,      first_val },
			{ SCOLOR_DEFAULT, "\n" },
			{ SCOLOR_DEFAULT, bi.summary },
		};

		return (ewputsegs_panel(segs, sizeof(segs) / sizeof(segs[0])));
	}
}
