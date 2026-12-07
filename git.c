#include <sys/queue.h>
#include <sys/wait.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "def.h"

#define GIT_HASH_MAX_LEN 64

struct blame_info {
	char	 hash[GIT_HASH_MAX_LEN + 1];
	char	 author[128];
	char	 summary[256];
	char	 tz[8];
	long	 epoch;
	int	 have_author;
	int	 have_summary;
	int	 have_time;
};

static int	 hash_prefix_len(const char *);
static int	 zero_hash(const char *);
static void	 trim_newline(char *);
static void	 format_author_date(long, const char *, char *, size_t);
static int	 parse_blame(FILE *, struct blame_info *, char *, size_t);
static int	 make_contents_file(struct buffer *, char *, size_t);
static int	 run_git_blame(const char *, const char *, const char *,
		     const char *, struct blame_info *, char *, size_t);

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
format_author_date(long epoch, const char *tz, char *buf, size_t len)
{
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
	    strftime(buf, len, "%Y-%m-%d", tm) == 0)
		(void)strlcpy(buf, "----------", len);
}

static int
parse_blame(FILE *fp, struct blame_info *bi, char *err, size_t errlen)
{
	char	 line[1024];
	int	 hashlen, seen_hash;

	seen_hash = FALSE;
	err[0] = '\0';
	while (fgets(line, sizeof(line), fp) != NULL) {
		trim_newline(line);
		if (!seen_hash) {
			if ((hashlen = hash_prefix_len(line)) != 0) {
				memcpy(bi->hash, line, hashlen);
				bi->hash[hashlen] = '\0';
				seen_hash = TRUE;
			} else if (err[0] == '\0' && line[0] != '\0')
				(void)strlcpy(err, line, errlen);
			continue;
		}
		if (strncmp(line, "author ", 7) == 0) {
			(void)strlcpy(bi->author, line + 7, sizeof(bi->author));
			bi->have_author = TRUE;
		} else if (strncmp(line, "author-time ", 12) == 0) {
			bi->epoch = strtol(line + 12, NULL, 10);
			bi->have_time = TRUE;
		} else if (strncmp(line, "author-tz ", 10) == 0)
			(void)strlcpy(bi->tz, line + 10, sizeof(bi->tz));
		else if (strncmp(line, "summary ", 8) == 0) {
			(void)strlcpy(bi->summary, line + 8, sizeof(bi->summary));
			bi->have_summary = TRUE;
		}
	}

	if (!seen_hash) {
		if (err[0] == '\0')
			(void)strlcpy(err, "git blame produced no output", errlen);
		return (FALSE);
	}
	if (!bi->have_author || !bi->have_summary || !bi->have_time) {
		(void)strlcpy(err, "unable to parse git blame output", errlen);
		return (FALSE);
	}
	return (TRUE);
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
		if (fwrite(ltext(lp), 1, llength(lp), fp) != (size_t)llength(lp)) {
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
run_git_blame(const char *cwd, const char *range, const char *contentfile,
    const char *fname, struct blame_info *bi, char *err, size_t errlen)
{
	FILE	*fp;
	pid_t	 pid, wpid;
	int	 fds[2], status, ok;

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
		execlp("git", "git", "-C", cwd, "blame",
		    "--line-porcelain", "-L", range, "--contents", contentfile,
		    "--", fname, (char *)NULL);
		dprintf(STDERR_FILENO, "can't execute git: %s\n", strerror(errno));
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
	ok = parse_blame(fp, bi, err, errlen);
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
			(void)strlcpy(err, "git blame failed", errlen);
		return (FALSE);
	}
	return (TRUE);
}

int
git_blame_line(int f, int n)
{
	struct blame_info	 bi;
	char			 contentfile[64], date[16], err[256], range[32];
	char			 shorthash[8];
	const char		*cwd;
	int			 ret;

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

	if (zero_hash(bi.hash))
		ewprintf("uncommitted  0000000  ----------  Not committed yet");
	else {
		format_author_date(bi.epoch, bi.tz, date, sizeof(date));
		memcpy(shorthash, bi.hash, 7);
		shorthash[7] = '\0';
		ewprintf("%s  %s  %s  %s", bi.author, shorthash, date,
		    bi.summary);
	}
	return (TRUE);
}
