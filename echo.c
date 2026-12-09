/*	$OpenBSD: echo.c,v 1.69 2022/10/15 17:01:14 op Exp $	*/

/* This file is in the public domain. */

/*
 *	Echo line reading and writing.
 *
 * Common routines for reading and writing characters in the echo line area
 * of the display screen. Used by the entire known universe.
 */

#include <sys/queue.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <term.h>

#include "def.h"
#include "syntax.h"
#include "funmap.h"
#include "key.h"
#include "macro.h"
#include "utf8.h"

static char	*veread(const char *, char *, size_t, int, va_list)
			__attribute__((__format__ (printf, 1, 0)));
static int	 complt(int, int, char *, size_t, int, int *);
static int	 complt_list(int, char *, int);
static void	 eformat(const char *, va_list)
			__attribute__((__format__ (printf, 1, 0)));
static void	 eputi(int, int);
static void	 eputl(long, int);
static void	 eputs(const char *);
static void	 eputc(char);
static void	 redraw_minibuf(const char *, int, int, int, int);
static struct list	*copy_list(struct list *);

int		epresf = FALSE;		/* stuff in echo line flag */

static int	mb_hscroll = 0;
static struct mgwin *echo_panel_wp = NULL;
static int	echo_panel_active = FALSE;

int
echo_panel_is_active(void)
{
	return (echo_panel_active);
}

void
echo_panel_restore(int redraw)
{
	struct mgwin	*wp;

	if (!echo_panel_active)
		return;
	echo_panel_active = FALSE;
	if (echo_panel_wp != NULL) {
		for (wp = wheadp; wp != NULL; wp = wp->w_wndp) {
			if (wp == echo_panel_wp) {
				if (nrow - 2 - wp->w_toprow >= 1)
					wp->w_ntrows = nrow - 2 - wp->w_toprow;
				wp->w_rflag |= WFFULL;
				break;
			}
		}
		echo_panel_wp = NULL;
	}
	sgarbf = TRUE;
	if (redraw)
		(void)update(CMODE);
}

/*
 * Erase the echo line.
 */
void
eerase(void)
{
	echo_panel_restore(TRUE);
	ttcolor(CTEXT);
	ttmove(nrow - 1, 0);
	tteeol();
	ttflush();
	epresf = FALSE;
}

/*
 * Ask a "yes" or "no" question.  Return ABORT if the user answers the
 * question with the abort ("^G") character.  Return FALSE for "no" and
 * TRUE for "yes".  No formatting services are available.  No newline
 * required.
 */
int
eyorn(const char *sp)
{
	int	 s;

	if (inmacro)
		return (TRUE);

	ewprintf("%s? (y or n) ", sp);
	for (;;) {
		s = getkey(FALSE);
		if (s == 'y' || s == 'Y' || s == ' ') {
			eerase();
			return (TRUE);
		}
		if (s == 'n' || s == 'N' || s == CCHR('M')) {
			eerase();
			return (FALSE);
		}
		if (s == CCHR('G')) {
			eerase();
			return (ctrlg(FFRAND, 1));
		}
		ewprintf("Please answer y or n.  %s? (y or n) ", sp);
	}
	/* NOTREACHED */
}

/*
 * Ask a "yes", "no" or "revert" question.  Return ABORT if the user answers
 * the question with the abort ("^G") character.  Return FALSE for "no",
 * TRUE for "yes" and REVERT for "revert". No formatting services are
 * available.  No newline required.
 */
int
eynorr(const char *sp)
{
	int	 s;

	if (inmacro)
		return (TRUE);

	ewprintf("%s? (y, n or r) ", sp);
	for (;;) {
		s = getkey(FALSE);
		if (s == 'y' || s == 'Y' || s == ' ') {
			eerase();
			return (TRUE);
		}
		if (s == 'n' || s == 'N' || s == CCHR('M')) {
			eerase();
			return (FALSE);
		}
		if (s == 'r' || s == 'R') {
			eerase();
			return (REVERT);
		}
		if (s == CCHR('G')) {
			eerase();
			return (ctrlg(FFRAND, 1));
		}
		ewprintf("Please answer y, n or r.");
	}
	/* NOTREACHED */
}

/*
 * Like eyorn, but for more important questions.  User must type all of
 * "yes" or "no" and the trailing newline.
 */
int
eyesno(const char *sp)
{
	char	 buf[64], *rep;

	if (inmacro)
		return (TRUE);

	rep = eread("%s? (yes or no) ", buf, sizeof(buf),
	    EFNUL | EFNEW | EFCR, sp);
	for (;;) {
		if (rep == NULL) {
			eerase();
			return (ABORT);
		}
		if (rep[0] != '\0') {
			if (macrodef) {
				struct line	*lp = maclcur;

				maclcur = lp->l_bp;
				maclcur->l_fp = lp->l_fp;
				free(lp);
			}
			if (strcasecmp(rep, "yes") == 0) {
				eerase();
				return (TRUE);
			}
			if (strcasecmp(rep, "no") == 0) {
				eerase();
				return (FALSE);
			}
		}
		rep = eread("Please answer yes or no.  %s? (yes or no) ",
		    buf, sizeof(buf), EFNUL | EFNEW | EFCR, sp);
	}
	/* NOTREACHED */
}

/*
 * This is the general "read input from the echo line" routine.  The basic
 * idea is that the prompt string "prompt" is written to the echo line, and
 * a one line reply is read back into the supplied "buf" (with maximum
 * length "len").
 * XXX: When checking for an empty return value, always check rep, *not* buf
 * as buf may be freed in pathological cases.
 */
char *
eread(const char *fmt, char *buf, size_t nbuf, int flag, ...)
{
	va_list	 ap;
	char	*rep;

	va_start(ap, flag);
	rep = veread(fmt, buf, nbuf, flag, ap);
	va_end(ap);
	return (rep);
}

static char *
veread(const char *fp, char *buf, size_t nbuf, int flag, va_list ap)
{
	int	 dynbuf = (buf == NULL);
	int	 cpos, epos;		/* cursor, end position in buf */
	int	 c, i, y;
	int	 cplflag;		/* display completion list */
	int	 cwin = FALSE;		/* completion list created */
	int	 mr, ml;		/* match left/right arrows */
	int	 esc;			/* position in esc pattern */
	struct buffer	*bp;			/* completion list buffer */
	struct mgwin	*wp;			/* window for compl list */
	int	 match;			/* esc match found */
	char	*ret;			/* return value */

	static char emptyval[] = "";	/* XXX hackish way to return err msg*/

	if (inmacro) {
		if (dynbuf) {
			if ((buf = malloc(maclcur->l_used + 1)) == NULL)
				return (NULL);
		} else if (maclcur->l_used >= nbuf)
			return (NULL);
		bcopy(maclcur->l_text, buf, maclcur->l_used);
		buf[maclcur->l_used] = '\0';
		maclcur = maclcur->l_fp;
		return (buf);
	}
	epos = cpos = 0;
	int mark_pos = -1;
	int prompt_col = 0;
	ml = mr = esc = 0;
	cplflag = FALSE;
	mb_hscroll = 0;

	if ((flag & EFNEW) != 0 || ttrow != nrow - 1) {
		ttcolor(CTEXT);
		ttmove(nrow - 1, 0);
		epresf = TRUE;
	} else
		eputc(' ');
	eformat(fp, ap);
	prompt_col = ttcol;
	if ((flag & EFDEF) != 0) {
		if (buf == NULL)
			return (NULL);
		eputs(buf);
		epos = cpos += strlen(buf);
	}
	tteeol();
	ttflush();
	for (;;) {
		c = getkey(FALSE);
		if ((flag & EFAUTO) != 0 && c == CCHR('I')) {
			if (cplflag == TRUE) {
				complt_list(flag, buf, cpos);
				cwin = TRUE;
			} else if (complt(flag, c, buf, nbuf, epos, &i) == TRUE) {
				cplflag = TRUE;
				epos += i;
				cpos = epos;
			}
			continue;
		}
		cplflag = FALSE;

		/* macOS sends non-breaking space (0xC2 0xA0) when Option-Space is pressed */
		if ((unsigned char)c == 0xC2) {
			int c2 = getkey(FALSE);
			if ((unsigned char)c2 == 0xA0) {
				/* Option-Space (M-SPC) on macOS: set mark */
				mark_pos = cpos;
				redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
				continue;
			} else {
				ungetkey(c2);
			}
		}

		if (esc > 0) { /* ESC sequence started */
			if (esc == 1) {
				if (c == ' ' || c == '@') {
					/* M-SPC or M-@: set mark and highlight selection */
					mark_pos = cpos;
					redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
					esc = 0;
					continue;
				}
				if (c == 'w' || c == 'W') {
					/* copy selection or whole minibuffer (M-w) */
					kdelete();
					int s1 = (mark_pos >= 0) ? (mark_pos < cpos ? mark_pos : cpos) : 0;
					int s2 = (mark_pos >= 0) ? (mark_pos < cpos ? cpos : mark_pos) : epos;
					for (i = s1; i < s2; i++)
						kinsert(buf[i], KFORW);
					kpush_clipboard();
					mark_pos = -1; /* clear selection after copying */
					redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
					esc = 0;
					continue;
				}
				if (c == 'b' || c == 'B') {
					/* backward-word */
					while (cpos > 0 && !ISWORD(buf[cpos - 1]))
						cpos--;
					while (cpos > 0 && ISWORD(buf[cpos - 1]))
						cpos--;
					redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
					esc = 0;
					continue;
				}
				if (c == 'f' || c == 'F') {
					/* forward-word */
					while (cpos < epos && !ISWORD(buf[cpos]))
						cpos++;
					while (cpos < epos && ISWORD(buf[cpos]))
						cpos++;
					redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
					esc = 0;
					continue;
				}
				if (c == 'd' || c == 'D') {
					/* kill-word forward */
					int delstart = cpos;
					int delend = cpos;
					while (delend < epos && !ISWORD(buf[delend]))
						delend++;
					while (delend < epos && ISWORD(buf[delend]))
						delend++;
					int delcount = delend - delstart;
					if (delcount > 0) {
						for (i = delstart; i + delcount < epos; i++)
							buf[i] = buf[i + delcount];
						epos -= delcount;
						mark_pos = -1;
						redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
					}
					esc = 0;
					continue;
				}
				if (c == '[' || c == 'O') {
					/* CSI or SS3 sequence */
					esc = 2;
					continue;
				}
				/* Unknown single-char Alt sequence: safely discard */
				esc = 0;
				continue;
			}

			if (esc == 2) {
				/* Standard cursor keys: \e[D or \eOD (Left), \e[C or \eOC (Right) */
				if (c == 'D') {
					c = CCHR('B');
					esc = 0;
				} else if (c == 'C') {
					c = CCHR('F');
					esc = 0;
				} else if (c == 'A' || c == 'B') {
					/* Up / Down ignored in standard minibuffer */
					esc = 0;
					continue;
				} else if (c >= '0' && c <= '9') {
					/* Extended parameter sequence: e.g. \e[32;3u or \e[1;5D */
					char pbuf[32];
					int plen = 0;
					pbuf[plen++] = (char)c;
					while (plen < (int)sizeof(pbuf) - 1 && charswaiting()) {
						int pc = getkey(FALSE);
						pbuf[plen++] = (char)pc;
						if ((pc >= 'A' && pc <= 'Z') || (pc >= 'a' && pc <= 'z') || pc == '~')
							break;
					}
					pbuf[plen] = '\0';
					/* Check for CSI u Option-Space: 32;3u or 32;2u */
					if (strcmp(pbuf, "32;3u") == 0 || strcmp(pbuf, "32;2u") == 0 ||
					    strcmp(pbuf, "27;3;32~") == 0) {
						mark_pos = cpos;
						redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
					} else if (pbuf[plen - 1] == 'D') {
						c = CCHR('B');
					} else if (pbuf[plen - 1] == 'C') {
						c = CCHR('F');
					}
					esc = 0;
					if (c == CCHR('B') || c == CCHR('F'))
						goto handle_cursor_key;
					continue;
				} else {
					/* Other escape code byte: safely terminate */
					esc = 0;
					continue;
				}
			}

			match = 0;
			if (ml == esc && key_left[ml] && c == key_left[ml]) {
				match++;
				if (key_left[++ml] == '\0') {
					c = CCHR('B');
					esc = 0;
				}
			}
			if (mr == esc && key_right[mr] && c == key_right[mr]) {
				match++;
				if (key_right[++mr] == '\0') {
					c = CCHR('F');
					esc = 0;
				}
			}
			if (match == 0) {
				esc = 0;
				continue;
				/* hack. how do we know esc pattern is done? */
			}
			if (esc > 0) {
				esc++;
				continue;
			}
		}
handle_cursor_key:
		switch (c) {
		case CCHR('A'): /* start of line */
			while (cpos > 0) {
				cpos--;
			}
			redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			break;
		case CCHR('D'):
			if (cpos != epos) {
				epos--;
				for (i = cpos; i < epos; i++) {
					buf[i] = buf[i + 1];
				}
				mark_pos = -1;
				redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			}
			break;
		case CCHR('E'): /* end of line */
			while (cpos < epos) {
				cpos++;
			}
			redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			break;
		case CCHR('B'): /* back */
			if (cpos > 0) {
				while (cpos > 0 && (unsigned char)buf[cpos - 1] >= 0x80 &&
				    (unsigned char)buf[cpos - 1] < 0xC0)
					cpos--;
				cpos--;
				redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			}
			break;
		case CCHR('F'): /* forw */
			if (cpos < epos) {
				int flen = 1;
				if ((unsigned char)buf[cpos] >= 0x80) {
					(void)utf8_width(&buf[cpos], epos - cpos, &flen);
					if (flen < 1)
						flen = 1;
				}
				cpos += flen;
				if (cpos > epos)
					cpos = epos;
				redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			}
			break;
		case CCHR('Y'): /* yank from kill buffer */
			i = 0;
			while ((y = kremove(i++)) >= 0 && y != *curbp->b_nlchr) {
				int t;
				if (dynbuf && epos + 1 >= nbuf) {
					void *newp;
					size_t newsize = epos + epos + 16;
					if ((newp = realloc(buf, newsize))
					    == NULL)
						goto memfail;
					buf = newp;
					nbuf = newsize;
				}
				if (!dynbuf && epos + 1 >= nbuf) {
					dobeep();
					ewprintf("Line too long. Press Control-g to escape.");
					goto skipkey;
				}
				for (t = epos; t > cpos; t--)
					buf[t] = buf[t - 1];
				buf[cpos++] = (char)y;
				epos++;
			}
			mark_pos = -1;
			redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			break;
		case CCHR('K'): /* copy here-EOL to kill buffer */
			kdelete();
			for (i = cpos; i < epos; i++)
				kinsert(buf[i], KFORW);
			epos = cpos;
			mark_pos = -1;
			redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			break;
		case CCHR('['):
			ml = mr = esc = 1;
			break;
		case CCHR('J'):
			c = CCHR('M');
			/* FALLTHROUGH */
		case CCHR('M'):			/* return, done */
			/* if there's nothing in the minibuffer, abort */
			if (epos == 0 && !(flag & EFNUL)) {
				(void)ctrlg(FFRAND, 0);
				ttflush();
				ret = NULL;
				goto done;
			}
			if ((flag & EFFUNC) != 0) {
				if (complt(flag, c, buf, nbuf, epos, &i)
				    == FALSE)
					continue;
				if (i > 0)
					epos += i;
			}
			buf[epos] = '\0';
			if ((flag & EFCR) != 0) {
				ttputc(CCHR('M'));
				ttflush();
			}
			if (macrodef) {
				struct line	*lp;

				if ((lp = lalloc(cpos)) == NULL)
					goto memfail;
				lp->l_fp = maclcur->l_fp;
				maclcur->l_fp = lp;
				lp->l_bp = maclcur;
				maclcur = lp;
				bcopy(buf, lp->l_text, cpos);
			}
			ret = buf;
			goto done;
		case CCHR('G'):			/* bell, abort */
			(void)ctrlg(FFRAND, 0);
			ttflush();
			ret = NULL;
			goto done;
		case CCHR('H'):			/* rubout, erase */
		case CCHR('?'):
			if (cpos != 0) {
				int delstart = cpos - 1;
				while (delstart > 0 && (unsigned char)buf[delstart] >= 0x80 &&
				    (unsigned char)buf[delstart] < 0xC0)
					delstart--;
				int delcount = cpos - delstart;
				for (i = delstart; i + delcount < epos; i++)
					buf[i] = buf[i + delcount];
				epos -= delcount;
				cpos = delstart;
				mark_pos = -1;
				redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			}
			break;
		case CCHR('X'):			/* kill line */
		case CCHR('U'):
			cpos = epos = 0;
			mark_pos = -1;
			redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
			break;
		case CCHR('W'):			/* kill to beginning of word */
			{
				int delend = cpos;
				while (cpos > 0 && !ISWORD(buf[cpos - 1]))
					cpos--;
				while (cpos > 0 && ISWORD(buf[cpos - 1]))
					cpos--;
				int delcount = delend - cpos;
				if (delcount > 0) {
					for (i = cpos; i + delcount < epos; i++)
						buf[i] = buf[i + delcount];
					epos -= delcount;
					mark_pos = -1;
					redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
				}
			}
			break;
		case CCHR('\\'):
		case CCHR('Q'):			/* quote next */
			c = getkey(FALSE);
			goto inschr;
		default:
			if (ISCTRL(c))
				break;
		inschr:
			if (dynbuf && epos + 1 >= nbuf) {
				void *newp;
				size_t newsize = epos + epos + 16;
				if ((newp = realloc(buf, newsize)) == NULL)
					goto memfail;
				buf = newp;
				nbuf = newsize;
			}
			if (!dynbuf && epos + 1 >= nbuf) {
				dobeep();
				ewprintf("Line too long. Press Control-g to escape.");
				goto skipkey;
			}
			for (i = epos; i > cpos; i--)
				buf[i] = buf[i - 1];
			buf[cpos++] = (char)c;
			epos++;
			redraw_minibuf(buf, epos, cpos, mark_pos, prompt_col);
		}

skipkey:	/* ignore key press */
;
	}
done:
	ttcolor(CTEXT);
	ttmove(nrow - 1, 0);
	tteeol();
	ttflush();
	epresf = FALSE;

	if (cwin == TRUE) {
		/* blow away cpltion window */
		bp = bfind("*Completions*", TRUE);
		if ((wp = popbuf(bp, WEPHEM)) != NULL) {
			if (wp->w_flag & WEPHEM) {
				curwp = wp;
				delwind(FFRAND, 1);
			} else {
				killbuffer(bp);
			}
		}
	}
	return (ret);
memfail:
	if (dynbuf && buf)
		free(buf);
	dobeep();
	ewprintf("Out of memory");
	return (emptyval);
}

/*
 * Do completion on a list of objects.
 * c is SPACE, TAB, or CR
 * return TRUE if matched (or partially matched)
 * FALSE is result is ambiguous,
 * ABORT on error.
 */
static int
complt(int flags, int c, char *buf, size_t nbuf, int cpos, int *nx)
{
	struct list	*lh, *lh2;
	struct list	*wholelist = NULL;
	int	 i, nxtra, nhits, bxtra, msglen, nshown;
	int	 wflag = FALSE;
	char	*msg;

	lh = lh2 = NULL;

	if ((flags & EFFUNC) != 0) {
		buf[cpos] = '\0';
		wholelist = lh = complete_function_list(buf);
	} else if ((flags & EFBUF) != 0) {
		lh = &(bheadp->b_list);
	} else if ((flags & EFFILE) != 0) {
		buf[cpos] = '\0';
		wholelist = lh = make_file_list(buf);
	} else
		panic("broken complt call: flags");

	if (c == ' ')
		wflag = TRUE;
	else if (c != '\t' && c != CCHR('M'))
		panic("broken complt call: c");

	nhits = 0;
	nxtra = HUGE;

	for (; lh != NULL; lh = lh->l_next) {
		if (memcmp(buf, lh->l_name, cpos) != 0)
			continue;
		if (nhits == 0)
			lh2 = lh;
		++nhits;
		if (lh->l_name[cpos] == '\0')
			nxtra = -1; /* exact match */
		else {
			bxtra = getxtra(lh, lh2, cpos, wflag);
			if (bxtra < nxtra)
				nxtra = bxtra;
			lh2 = lh;
		}
	}
	if (nhits == 0)
		msg = " [No match]";
	else if (nhits > 1 && nxtra == 0)
		msg = " [Ambiguous. Ctrl-G to cancel]";
	else {
		/*
		 * Being lazy - ought to check length, but all things
		 * autocompleted have known types/lengths.
		 */
		if (nxtra < 0 && nhits > 1 && c == ' ')
			nxtra = 1; /* ??? */
		for (i = 0; i < nxtra && cpos < nbuf; ++i) {
			buf[cpos] = lh2->l_name[cpos];
			eputc(buf[cpos++]);
		}
		/* XXX should grow nbuf */
		ttflush();
		free_file_list(wholelist);
		*nx = nxtra;
		if (nxtra < 0 && c != CCHR('M')) /* exact */
			*nx = 0;
		return (TRUE);
	}

	/*
	 * wholelist is NULL if we are doing buffers.  Want to free lists
	 * that were created for us, but not the buffer list!
	 */
	free_file_list(wholelist);

	/* Set up backspaces, etc., being mindful of echo line limit. */
	msglen = strlen(msg);
	nshown = (ttcol + msglen + 2 > ncol) ?
		ncol - ttcol - 2 : msglen;
	eputs(msg);
	ttcol -= (i = nshown);	/* update ttcol!		 */
	while (i--)		/* move back before msg		 */
		ttputc('\b');
	ttflush();		/* display to user		 */
	i = nshown;
	while (i--)		/* blank out on next flush	 */
		eputc(' ');
	ttcol -= (i = nshown);	/* update ttcol on BS's		 */
	while (i--)
		ttputc('\b');	/* update ttcol again!		 */
	*nx = nxtra;
	return ((nhits > 0) ? TRUE : FALSE);
}

/*
 * Do completion on a list of objects, listing instead of completing.
 */
static int
complt_list(int flags, char *buf, int cpos)
{
	struct list	*lh, *lh2, *lh3;
	struct list	*wholelist = NULL;
	struct buffer	*bp;
	int	 i, maxwidth, width;
	int	 preflen = 0;
	int	 oldrow = ttrow;
	int	 oldcol = ttcol;
	int	 oldhue = tthue;
	char	 *linebuf;
	size_t	 linesize, len;
	char *cp;

	lh = NULL;

	ttflush();

	/* The results are put into a completion buffer. */
	bp = bfind("*Completions*", TRUE);
	if (bclear(bp) == FALSE)
		return (FALSE);
	bp->b_flag |= BFREADONLY;

	/*
	 * First get the list of objects.  This list may contain only
	 * the ones that complete what has been typed, or may be the
	 * whole list of all objects of this type.  They are filtered
	 * later in any case.  Set wholelist if the list has been
	 * cons'ed up just for us, so we can free it later.  We have
	 * to copy the buffer list for this function even though we
	 * didn't for complt.  The sorting code does destructive
	 * changes to the list, which we don't want to happen to the
	 * main buffer list!
	 */
	if ((flags & EFBUF) != 0)
		wholelist = lh = copy_list(&(bheadp->b_list));
	else if ((flags & EFFUNC) != 0) {
		buf[cpos] = '\0';
		wholelist = lh = complete_function_list(buf);
	} else if ((flags & EFFILE) != 0) {
		buf[cpos] = '\0';
		wholelist = lh = make_file_list(buf);
		/*
		 * We don't want to display stuff up to the / for file
		 * names preflen is the list of a prefix of what the
		 * user typed that should not be displayed.
		 */
		cp = strrchr(buf, '/');
		if (cp)
			preflen = cp - buf + 1;
	} else
		panic("broken complt call: flags");

	/*
	 * Sort the list, since users expect to see it in alphabetic
	 * order.
	 */
	lh2 = lh;
	while (lh2 != NULL) {
		lh3 = lh2->l_next;
		while (lh3 != NULL) {
			if (strcmp(lh2->l_name, lh3->l_name) > 0) {
				cp = lh2->l_name;
				lh2->l_name = lh3->l_name;
				lh3->l_name = cp;
			}
			lh3 = lh3->l_next;
		}
		lh2 = lh2->l_next;
	}

	/*
	 * First find max width of object to be displayed, so we can
	 * put several on a line.
	 */
	maxwidth = 0;
	lh2 = lh;
	while (lh2 != NULL) {
		for (i = 0; i < cpos; ++i) {
			if (buf[i] != lh2->l_name[i])
				break;
		}
		if (i == cpos) {
			width = strlen(lh2->l_name);
			if (width > maxwidth)
				maxwidth = width;
		}
		lh2 = lh2->l_next;
	}
	maxwidth += 1 - preflen;

	/*
	 * Now do the display.  Objects are written into linebuf until
	 * it fills, and then put into the help buffer.
	 */
	linesize = (ncol > maxwidth ? ncol : maxwidth) + 1;
	if ((linebuf = malloc(linesize)) == NULL) {
		free_file_list(wholelist);
		return (FALSE);
	}
	width = 0;

	/*
	 * We're going to strlcat() into the buffer, so it has to be
	 * NUL terminated.
	 */
	linebuf[0] = '\0';
	for (lh2 = lh; lh2 != NULL; lh2 = lh2->l_next) {
		for (i = 0; i < cpos; ++i) {
			if (buf[i] != lh2->l_name[i])
				break;
		}
		/* if we have a match */
		if (i == cpos) {
			/* if it wraps */
			if ((width + maxwidth) > ncol) {
				addline(bp, linebuf);
				linebuf[0] = '\0';
				width = 0;
			}
			len = strlcat(linebuf, lh2->l_name + preflen,
			    linesize);
			width += maxwidth;
			if (len < width && width < linesize) {
				/* pad so the objects nicely line up */
				memset(linebuf + len, ' ',
				    maxwidth - strlen(lh2->l_name + preflen));
				linebuf[width] = '\0';
			}
		}
	}
	if (width > 0)
		addline(bp, linebuf);
	free(linebuf);

	/*
	 * Note that we free lists only if they are put in wholelist lists
	 * that were built just for us should be freed.  However when we use
	 * the buffer list, obviously we don't want it freed.
	 */
	free_file_list(wholelist);
	popbuftop(bp, WEPHEM);	/* split the screen and put up the help
				 * buffer */
	update(CMODE);		/* needed to make the new stuff actually
				 * appear */
	ttmove(oldrow, oldcol);	/* update leaves cursor in arbitrary place */
	ttcolor(oldhue);	/* with arbitrary color */
	ttflush();
	return (0);
}

/*
 * The "lp1" and "lp2" point to list structures.  The "cpos" is a horizontal
 * position in the name.  Return the longest block of characters that can be
 * autocompleted at this point.  Sometimes the two symbols are the same, but
 * this is normal.
 */
int
getxtra(struct list *lp1, struct list *lp2, int cpos, int wflag)
{
	int	i;

	i = cpos;
	for (;;) {
		if (lp1->l_name[i] != lp2->l_name[i])
			break;
		if (lp1->l_name[i] == '\0')
			break;
		++i;
		if (wflag && !ISWORD(lp1->l_name[i - 1]))
			break;
	}
	return (i - cpos);
}

/*
 * Special "printf" for the echo line.  Each call to "ewprintf" starts a
 * new line in the echo area, and ends with an erase to end of the echo
 * line.  The formatting is done by a call to the standard formatting
 * routine.
 */
void
ewprintf(const char *fmt, ...)
{
	va_list	 ap;

	if (inmacro)
		return;

	echo_panel_restore(TRUE);
	va_start(ap, fmt);
	ttcolor(CTEXT);
	ttmove(nrow - 1, 0);
	eformat(fmt, ap);
	va_end(ap);
	tteeol();
	ttflush();
	epresf = TRUE;
}

void
ewputsegs(const struct echo_seg *segs, size_t nsegs)
{
	size_t	 i;

	if (inmacro)
		return;

	echo_panel_restore(TRUE);
	ttmove(nrow - 1, 0);
	for (i = 0; i < nsegs; i++) {
		if (segs[i].text == NULL || segs[i].text[0] == '\0')
			continue;
		ttcolor(segs[i].color);
		eputs(segs[i].text);
	}
	ttcolor(CTEXT);
	tteeol();
	ttflush();
	epresf = TRUE;
}

static struct mgwin *
echo_bottom_window(void)
{
	struct mgwin	*wp, *best = NULL;

	for (wp = wheadp; wp != NULL; wp = wp->w_wndp)
		if (best == NULL || wp->w_toprow + wp->w_ntrows >=
		    best->w_toprow + best->w_ntrows)
			best = wp;
	return (best);
}

static int
segs_wrap_pass(const struct echo_seg *segs, size_t nsegs,
    int max_col, int draw, int top_row, int max_rows)
{
	size_t	 i;
	int	 row = 0, col = 0, k;

	if (max_col < 1)
		return (1);
	if (draw)
		ttmove(top_row, 0);

	for (i = 0; i < nsegs; i++) {
		const char *p = segs[i].text;

		if (p == NULL || *p == '\0')
			continue;
		while (*p != '\0') {
			unsigned char	 c = (unsigned char)*p;
			int		 len = 1, w = 1, kind = 0;

			if (c == '\n') {
				if (draw) {
					ttcolor(CTEXT);
					tteeol();
				}
				row++;
				col = 0;
				p++;
				if (draw && row >= max_rows)
					return (max_rows);
				if (draw)
					ttmove(top_row + row, 0);
				continue;
			}
			if (c < 0x80) {
				if (ISCTRL(c)) {
					kind = 1;
					w = 2;
				}
			} else {
				w = utf8_width(p, UTF8_MAX_BYTES, &len);
				if (w < 0) {
					kind = -1;
					w = 1;
					len = 1;
				}
			}

			if (col > 0 && col + w > max_col) {
				if (draw) {
					ttcolor(CTEXT);
					tteeol();
				}
				row++;
				col = 0;
				if (draw && row >= max_rows)
					return (max_rows);
				if (draw)
					ttmove(top_row + row, 0);
			}

			if (draw && row < max_rows) {
				ttcolor(segs[i].color);
				if (kind > 0) {
					ttputc('^');
					ttputc(CCHR(c));
				} else if (kind < 0) {
					ttputc('?');
				} else {
					for (k = 0; k < len; k++)
						ttputc(p[k]);
				}
			}
			col += w;
			p += len;
		}
	}

	if (draw) {
		if (row < max_rows) {
			ttcolor(CTEXT);
			tteeol();
		}
		for (k = row + 1; k < max_rows; k++) {
			ttmove(top_row + k, 0);
			tteeol();
		}
	}
	return (row + 1);
}

int
ewputsegs_panel(const struct echo_seg *segs, size_t nsegs)
{
	struct mgwin	*bwp;
	int		 need_rows, v, max_borrow, max_col;

	echo_panel_restore(TRUE);
	max_col = ncol - 2;
	need_rows = segs_wrap_pass(segs, nsegs, max_col, FALSE, 0, 0);
	if (need_rows <= 1 || inmacro) {
		ewputsegs(segs, nsegs);
		return (TRUE);
	}

	bwp = echo_bottom_window();
	if (bwp == NULL) {
		ewputsegs(segs, nsegs);
		return (TRUE);
	}
	max_borrow = bwp->w_ntrows - 1;
	if (max_borrow > nrow - 2)
		max_borrow = nrow - 2;
	if (max_borrow < 1) {
		ewputsegs(segs, nsegs);
		return (TRUE);
	}

	v = (need_rows - 1 <= max_borrow) ? (need_rows - 1) : max_borrow;
	bwp->w_ntrows -= v;
	bwp->w_rflag |= WFFULL;
	(void)update(CMODE);

	(void)segs_wrap_pass(segs, nsegs, max_col, TRUE,
	    nrow - 1 - v, v + 1);
	ttcolor(CTEXT);
	ttflush();

	echo_panel_wp = bwp;
	echo_panel_active = TRUE;
	epresf = TRUE;
	return (TRUE);
}

/*
 * Printf style formatting. This is called by "ewprintf" to provide
 * formatting services to its clients.  The move to the start of the
 * echo line, and the erase to the end of the echo line, is done by
 * the caller. 
 * %c prints the "name" of the supplied character.
 * %k prints the name of the current key (and takes no arguments).
 * %d prints a decimal integer
 * %o prints an octal integer
 * %p prints a pointer
 * %s prints a string
 * %ld prints a long word
 * Anything else is echoed verbatim
 */
static void
eformat(const char *fp, va_list ap)
{
	char	kname[NKNAME], tmp[100], *cp;
	int	c;

	while ((c = *fp++) != '\0') {
		if (c != '%')
			eputc(c);
		else {
			c = *fp++;
			switch (c) {
			case 'c':
				getkeyname(kname, sizeof(kname),
				    va_arg(ap, int));
				eputs(kname);
				break;

			case 'k':
				for (cp = kname, c = 0; c < key.k_count; c++) {
					if (c)
						*cp++ = ' ';
					cp = getkeyname(cp, sizeof(kname) -
					    (cp - kname) - 1, key.k_chars[c]);
				}
				eputs(kname);
				break;

			case 'd':
				eputi(va_arg(ap, int), 10);
				break;

			case 'o':
				eputi(va_arg(ap, int), 8);
				break;

			case 'p':
				snprintf(tmp, sizeof(tmp), "%p",
				    va_arg(ap, void *));
				eputs(tmp);
				break;

			case 's':
				eputs(va_arg(ap, char *));
				break;

			case 'l':
				/* explicit longword */
				c = *fp++;
				switch (c) {
				case 'd':
					eputl(va_arg(ap, long), 10);
					break;
				default:
					eputc(c);
					break;
				}
				break;

			default:
				eputc(c);
			}
		}
	}
}

/*
 * Put integer, in radix "r".
 */
static void
eputi(int i, int r)
{
	int	 q;

	if (i < 0) {
		eputc('-');
		i = -i;
	}
	if ((q = i / r) != 0)
		eputi(q, r);
	eputc(i % r + '0');
}

/*
 * Put long, in radix "r".
 */
static void
eputl(long l, int r)
{
	long	 q;

	if (l < 0) {
		eputc('-');
		l = -l;
	}
	if ((q = l / r) != 0)
		eputl(q, r);
	eputc((int)(l % r) + '0');
}

/*
 * Put string, advancing ttcol by UTF-8 display width without splitting
 * multi-byte characters at the echo-line boundary.
 */
static void
eputs(const char *s)
{
	int	 len, w, k;

	while (*s != '\0') {
		unsigned char c = (unsigned char)*s;

		if (c < 0x80) {
			eputc(*s++);
			continue;
		}
		w = utf8_width(s, UTF8_MAX_BYTES, &len);
		if (w < 0) {
			if (ttcol + 2 >= ncol)
				break;
			ttputc('?');
			++ttcol;
			++s;
			continue;
		}
		if (ttcol + w + 1 >= ncol)
			break;
		for (k = 0; k < len; k++)
			ttputc(s[k]);
		ttcol += w;
		s += len;
	}
}

/*
 * Put character.  Watch for control characters, and for the line getting
 * too long.
 */
static void
eputc(char c)
{
	if (ISCTRL(c)) {
		if (ttcol + 3 >= ncol)
			return;
		ttputc('^');
		ttputc(CCHR(c));
		ttcol += 2;
		return;
	}
	if (ttcol + 2 < ncol) {
		ttputc(c);
		++ttcol;
	}
}

static void
redraw_minibuf(const char *buf, int epos, int cpos, int mark_pos, int prompt_col)
{
	int avail_cols = (ncol - 1) - prompt_col;
	if (avail_cols < 1)
		avail_cols = 1;

	if (prompt_col >= ncol - 2) {
		ttrow = ttcol = HUGE;
		ttmove(nrow - 1, prompt_col < ncol - 1 ? prompt_col : ncol - 2);
		tteeol();
		ttflush();
		return;
	}

	int total_width = 0;
	int cursor_col = 0;
	int i = 0;

	while (i < epos) {
		int len = 1, w = 1;
		unsigned char c = (unsigned char)buf[i];

		if (ISCTRL(c)) {
			w = 2;
			len = 1;
		} else if (c >= 0x80) {
			w = utf8_width(&buf[i], epos - i, &len);
			if (w < 0) {
				w = 1;
				len = 1;
			}
		}
		if (i < cpos)
			cursor_col += w;
		total_width += w;
		i += len;
	}

	if (total_width < avail_cols) {
		mb_hscroll = 0;
	} else {
		int wcols = avail_cols - 2;
		if (wcols < 1)
			wcols = 1;
		int margin = 5;
		if (margin * 2 >= wcols)
			margin = (wcols > 2) ? 1 : 0;

		if (cursor_col < mb_hscroll + margin) {
			mb_hscroll = cursor_col - margin;
			if (mb_hscroll < 0)
				mb_hscroll = 0;
		} else if (cursor_col >= mb_hscroll + wcols - margin) {
			mb_hscroll = cursor_col - (wcols - margin - 1);
		}
		if (mb_hscroll > 0 && mb_hscroll > total_width - wcols) {
			mb_hscroll = total_width - wcols;
			if (mb_hscroll < 0)
				mb_hscroll = 0;
		}
	}

	if (mb_hscroll > 0) {
		int col = 0;
		i = 0;
		while (i < epos) {
			int len = 1, w = 1;
			unsigned char c = (unsigned char)buf[i];

			if (ISCTRL(c)) {
				w = 2;
				len = 1;
			} else if (c >= 0x80) {
				w = utf8_width(&buf[i], epos - i, &len);
				if (w < 0) {
					w = 1;
					len = 1;
				}
			}
			if (col < mb_hscroll && col + w > mb_hscroll) {
				mb_hscroll = col;
				break;
			}
			col += w;
			i += len;
		}
	}

	int has_left = (mb_hscroll > 0) ? 1 : 0;
	int text_start_col = prompt_col + has_left;
	int max_screen_col = ncol - 2;

	int rem_width = total_width - mb_hscroll;
	int has_right = (text_start_col + rem_width > max_screen_col) ? 1 : 0;
	int text_end_col = has_right ? (max_screen_col - 1) : max_screen_col;
	if (text_end_col < text_start_col)
		text_end_col = text_start_col;

	int s1 = -1, s2 = -1;
	if (mark_pos >= 0) {
		if (mark_pos == cpos) {
			s1 = cpos;
			int slen = 1;
			if (cpos < epos && (unsigned char)buf[cpos] >= 0x80) {
				(void)utf8_width(&buf[cpos], epos - cpos, &slen);
				if (slen < 1)
					slen = 1;
			}
			s2 = (cpos < epos) ? cpos + slen : cpos;
		} else {
			s1 = (mark_pos < cpos) ? mark_pos : cpos;
			s2 = (mark_pos < cpos) ? cpos : mark_pos;
		}
	}

	ttrow = ttcol = HUGE;
	ttmove(nrow - 1, prompt_col);
	tthue = CNONE;
	ttcolor(CTEXT);
	tteeol();

	if (has_left) {
		ttcolor(CTEXT);
		ttputc('$');
	}

	int cur_screen_col = text_start_col;
	int in_prev_sel = 0;
	int rel_col = 0;
	i = 0;

	while (i < epos) {
		int len = 1, w = 1;
		unsigned char c = (unsigned char)buf[i];

		if (ISCTRL(c)) {
			w = 2;
			len = 1;
		} else if (c >= 0x80) {
			w = utf8_width(&buf[i], epos - i, &len);
			if (w < 0) {
				w = 1;
				len = 1;
			}
		}

		if (rel_col + w <= mb_hscroll) {
			rel_col += w;
			i += len;
			continue;
		}

		if (cur_screen_col + w - 1 > text_end_col)
			break;

		int in_sel = (s1 >= 0 && i >= s1 && i < s2);
		if (in_sel != in_prev_sel) {
			if (in_sel)
				ttcolor(SCOLOR_DEFAULT | REGION_BIT);
			else
				ttcolor(CTEXT);
			in_prev_sel = in_sel;
		}
		if (ISCTRL(c)) {
			ttputc('^');
			ttputc(CCHR(c));
		} else {
			for (int k = 0; k < len; k++)
				ttputc(buf[i + k]);
		}
		cur_screen_col += w;
		rel_col += w;
		i += len;
	}

	if (in_prev_sel)
		ttcolor(CTEXT);

	if (has_right) {
		while (cur_screen_col < max_screen_col) {
			ttputc(' ');
			cur_screen_col++;
		}
		ttcolor(CTEXT);
		ttputc('$');
		cur_screen_col++;
	}

	ttcolor(CTEXT);
	ttcol = cur_screen_col;
	tteeol();

	int target_col = prompt_col + has_left + (cursor_col - mb_hscroll);
	int max_cursor_col = has_right ? (ncol - 3) : (ncol - 2);
	if (target_col > max_cursor_col)
		target_col = max_cursor_col;
	if (target_col < prompt_col)
		target_col = prompt_col;
	if (target_col >= ncol - 1)
		target_col = ncol - 2;

	ttcol = HUGE;
	ttmove(nrow - 1, target_col);
	ttflush();
}

void
free_file_list(struct list *lp)
{
	struct list	*next;

	while (lp) {
		next = lp->l_next;
		free(lp->l_name);
		free(lp);
		lp = next;
	}
}

static struct list *
copy_list(struct list *lp)
{
	struct list	*current, *last, *nxt;

	last = NULL;
	while (lp) {
		current = malloc(sizeof(struct list));
		if (current == NULL) {
			/* Free what we have allocated so far */
			for (current = last; current; current = nxt) {
				nxt = current->l_next;
				free(current->l_name);
				free(current);
			}
			return (NULL);
		}
		current->l_next = last;
		current->l_name = strdup(lp->l_name);
		last = current;
		lp = lp->l_next;
	}
	return (last);
}
