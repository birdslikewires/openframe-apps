// SPDX-License-Identifier: GPL-3.0-or-later
// Calculator: the sums, worked out in decimal (libmpdec), so 0.1 + 0.2 is 0.3 and money adds up
// to the penny, and the tape they go on, kept in tape.txt in the app's own folder.
//
// The keys work as a pocket calculator's do, each operator as it comes (2 + 3 × 4 = 20), and
// the tape says so a line at a time. % is shop maths: 200 + 10% is 220, 200 − 10% is 180,
// 50 × 10% is 5, and 10% on its own is 0.1.
#define _GNU_SOURCE
#include <mpdecimal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "calculator.h"

struct line tape[TAPE_MAX];
int n_tape;
struct calc cs;
static struct line torn[TAPE_MAX];
static int n_torn;
static char dir[256];
static mpd_context_t ctx;

void calc_init(void) {
	mpd_ieee_context(&ctx, MPD_DECIMAL128); // 34 digits as it works, rounded to DIGITS only to be shown
	ctx.round = MPD_ROUND_HALF_UP;
	ctx.traps = 0; // (no signal: what went wrong is read from the status)
}

static mpd_t *num(const char *s) {
	uint32_t st = 0;
	mpd_t *r = mpd_qnew();
	mpd_qset_string(r, s && s[0] && strcmp(s, "-") ? s : "0", &ctx, &st);
	return r;
}

// v as it's shown: rounded to DIGITS significant digits; trailing zeros dropped, but two places
// kept where it had exactly two (money: 1,590.50, not 1,590.5). False if it's too big to show.
static bool shown(const mpd_t *v, mpd_t *r) {
	uint32_t st = 0;
	if (mpd_isspecial(v)) return false;
	int exact = v->exp < 0 ? (int)-v->exp : 0;
	mpd_context_t c = ctx;
	c.prec = DIGITS;
	mpd_qplus(r, v, &c, &st);
	if (mpd_isspecial(r) || (!mpd_iszero(r) && mpd_adjexp(r) >= DIGITS)) return false;
	if (r->exp < -DIGITS) mpd_qrescale(r, r, -DIGITS, &ctx, &st); // (a tiny one: to 12 places, which may make it 0)
	int rounded = r->exp < 0 ? (int)-r->exp : 0;
	int keep = exact == 2 ? (rounded < 2 ? rounded : 2) : 0;
	mpd_qreduce(r, r, &ctx, &st);
	int now = r->exp < 0 ? (int)-r->exp : 0;
	mpd_qrescale(r, r, -(now > keep ? now : keep), &ctx, &st); // (and 1E+2 back to 100)
	if (mpd_iszero(r)) mpd_set_positive(r);
	return true;
}

static void minus_sign(const char *s, char *out, size_t n) { // '-' as U+2212, the typographic minus
	if (s[0] == '-') snprintf(out, n, "\xe2\x88\x92%s", s + 1);
	else snprintf(out, n, "%s", s);
}

static void fmt_value_of(const mpd_t *v, char *out, size_t n) {
	mpd_t *r = mpd_qnew();
	if (!shown(v, r)) snprintf(out, n, "?");
	else {
		uint32_t st = 0;
		char *s = mpd_qformat(r, ",f", &ctx, &st);
		if (s) { minus_sign(s, out, n); mpd_free(s); }
		else snprintf(out, n, "?");
	}
	mpd_del(r);
}

void fmt_value(const char *val, char *out, size_t n) {
	mpd_t *v = num(val);
	fmt_value_of(v, out, n);
	mpd_del(v);
}

void fmt_typed(const char *e, char *out, size_t n) {
	char b[80];
	size_t o = 0;
	const char *p = e;
	if (*p == '-') { memcpy(b, "\xe2\x88\x92", 3); o = 3; p++; }
	size_t ilen = strcspn(p, ".");
	for (size_t i = 0; i < ilen && o < sizeof b - 2; i++) {
		if (i && (ilen - i) % 3 == 0) b[o++] = ',';
		b[o++] = p[i];
	}
	for (p += ilen; *p && o < sizeof b - 1; p++) b[o++] = *p;
	b[o] = 0;
	snprintf(out, n, "%s", b);
}

const char *error_text(const char *code) {
	if (!strcmp(code, "div0")) return "We can't divide by zero";
	return "That's too big for us";
}

static void tostr(const mpd_t *v, char *out, size_t n) {
	char *s = mpd_to_sci(v, 0);
	snprintf(out, n, "%s", s ? s : "0");
	if (s) mpd_free(s);
}

/* ---- the tape ---- */

static int tape_add(int kind, char op, const char *val) {
	if (n_tape == TAPE_MAX) { memmove(tape, tape + 1, (TAPE_MAX - 1) * sizeof *tape); n_tape--; } // (the oldest goes)
	struct line *l = &tape[n_tape++];
	l->kind = kind;
	l->op = op;
	snprintf(l->val, sizeof l->val, "%s", val ? val : "");
	return 1;
}

static const char kinds[] = "nprec"; // L_NUM, L_PCT, L_RESULT, L_ERROR, L_CLEARED, as the file has them

static bool write_file(const char *name, void (*each)(FILE *f)) {
	char p[300], tmp[310];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	snprintf(tmp, sizeof tmp, "%s.new", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return false;
	each(f);
	if (fflush(f) == 0 && fsync(fileno(f)) == 0 && fclose(f) == 0 && rename(tmp, p) == 0) return true;
	unlink(tmp);
	return false;
}

static void tape_lines(FILE *f) {
	fprintf(f, "# Calculator's tape, oldest first: n (a number), p (a number with %%), r (a result), e (an error), c (cleared), then the operator before it (. for none) and the number, a tab between each\n");
	for (int i = 0; i < n_tape; i++) fprintf(f, "%c\t%c\t%s\n", kinds[tape[i].kind], tape[i].op ? tape[i].op : '.', tape[i].val);
}
void tape_save(void) { if (dir[0]) write_file("tape.txt", tape_lines); }

static void state_line(FILE *f) {
	fprintf(f, "# The sum being done as Calculator was closed: what was typed, the total so far, whether there was one, the operator waiting (. for none), and whether the sum was finished\n");
	fprintf(f, "%s\t%s\t%d\t%c\t%d\n", cs.entry[0] ? cs.entry : ".", cs.acc[0] ? cs.acc : "0", cs.have_acc, cs.op ? cs.op : '.', cs.done);
}
void state_save(void) { if (dir[0]) write_file("state.txt", state_line); }

static bool valid_num(const char *s) {
	if (*s == '-') s++;
	int dots = 0, digits = 0;
	for (; *s; s++) {
		if (*s == '.') dots++;
		else if (*s >= '0' && *s <= '9') digits++;
		else return false;
	}
	return dots <= 1;
}

bool calc_load(const char *d) {
	snprintf(dir, sizeof dir, "%s", d);
	char p[300], line[256];
	snprintf(p, sizeof p, "%s/tape.txt", dir);
	FILE *f = fopen(p, "r");
	if (f) {
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\r\n")] = 0;
			if (line[0] == '#' || !line[0]) continue;
			char *rest = line, *k = strsep(&rest, "\t"), *op = strsep(&rest, "\t"), *val = rest;
			const char *kp = k && k[0] && !k[1] ? strchr(kinds, k[0]) : NULL;
			if (!kp || !op || !val || strlen(op) != 1 || !strchr(".+-*/=", op[0])) continue;
			int kind = (int)(kp - kinds);
			if ((kind == L_NUM || kind == L_PCT || kind == L_RESULT) && !val[0]) continue;
			tape_add(kind, op[0] == '.' ? 0 : op[0], val);
		}
		fclose(f);
	}
	snprintf(p, sizeof p, "%s/state.txt", dir);
	f = fopen(p, "r");
	if (f) {
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\r\n")] = 0;
			if (line[0] == '#' || !line[0]) continue;
			char *rest = line, *e = strsep(&rest, "\t"), *acc = strsep(&rest, "\t"), *have = strsep(&rest, "\t"), *op = strsep(&rest, "\t"), *done = rest;
			if (!e || !acc || !have || !op || !done || strlen(op) != 1 || !strchr(".+-*/", op[0])) break;
			if (strcmp(e, ".") && valid_num(e) && strlen(e) < sizeof cs.entry) snprintf(cs.entry, sizeof cs.entry, "%s", e);
			mpd_t *a = num(acc);
			if (!mpd_isspecial(a)) snprintf(cs.acc, sizeof cs.acc, "%s", acc);
			mpd_del(a);
			cs.have_acc = !strcmp(have, "1");
			cs.op = op[0] == '.' ? 0 : op[0];
			cs.done = !strcmp(done, "1");
			if (!cs.have_acc) cs.op = 0, cs.done = false;
			break;
		}
		fclose(f);
	}
	return true;
}

void tape_tear(void) {
	if (!n_tape) return;
	memcpy(torn, tape, (size_t)n_tape * sizeof *tape);
	n_torn = n_tape;
	n_tape = 0;
	tape_save();
}

bool tape_put_back(void) {
	if (!n_torn) return false;
	int keep = n_torn + n_tape > TAPE_MAX ? TAPE_MAX - n_tape : n_torn; // (the newest of what was torn off, if there's no room for all)
	memmove(tape + keep, tape, (size_t)n_tape * sizeof *tape);
	memcpy(tape, torn + (n_torn - keep), (size_t)keep * sizeof *tape);
	n_tape += keep;
	n_torn = 0;
	tape_save();
	return true;
}

void tape_forget_torn(void) { n_torn = 0; }

/* ---- the keys ---- */

// a op b (pct: b is a percentage, shop maths), into out in full; NULL if it worked, else what went wrong
static const char *work(const char *a, char op, const char *b, bool pct, char *out, size_t n) {
	uint32_t st = 0;
	mpd_t *x = num(a), *y = num(b), *r = mpd_qnew(), *t = mpd_qnew(), *hundred = num("100");
	if (pct) {
		mpd_qdiv(t, y, hundred, &ctx, &st); // b as a fraction
		switch (op) {
		case '+': mpd_qmul(y, x, t, &ctx, &st); mpd_qadd(r, x, y, &ctx, &st); break;
		case '-': mpd_qmul(y, x, t, &ctx, &st); mpd_qsub(r, x, y, &ctx, &st); break;
		case '*': mpd_qmul(r, x, t, &ctx, &st); break;
		case '/': mpd_qdiv(r, x, t, &ctx, &st); break;
		default: mpd_qcopy(r, t, &st); break;
		}
	} else {
		switch (op) {
		case '+': mpd_qadd(r, x, y, &ctx, &st); break;
		case '-': mpd_qsub(r, x, y, &ctx, &st); break;
		case '*': mpd_qmul(r, x, y, &ctx, &st); break;
		case '/': mpd_qdiv(r, x, y, &ctx, &st); break;
		default: mpd_qcopy(r, y, &st); break;
		}
	}
	const char *err = NULL;
	mpd_t *s = mpd_qnew();
	if (st & (MPD_Division_by_zero | MPD_Division_undefined)) err = "div0";
	else if ((st & MPD_Invalid_operation) || !shown(r, s)) err = "big";
	else {
		if (mpd_iszero(r)) mpd_set_positive(r); // (no −0)
		tostr(r, out, n);
	}
	mpd_del(x); mpd_del(y); mpd_del(r); mpd_del(t); mpd_del(hundred); mpd_del(s);
	return err;
}

static void reset(void) { memset(&cs, 0, sizeof cs); }

static int fail(const char *err) {
	tape_add(L_ERROR, 0, err);
	reset();
	return 1;
}

static void fresh(void) { // a number typed after a sum's finished starts the next
	if (cs.done) reset();
}

static int digits_in(const char *s) { int d = 0; for (; *s; s++) d += *s >= '0' && *s <= '9'; return d; }

// The number typed, finished: onto the tape, and into the total. Returns the lines added, or -1 if it went wrong (an error's on the tape)
static int take_entry(bool pct) {
	char e[40];
	snprintf(e, sizeof e, "%s", cs.entry);
	size_t l = strlen(e);
	if (l && e[l - 1] == '.') e[--l] = 0; // ("5." is 5)
	if (!strcmp(e, "-") || !l) snprintf(e, sizeof e, "0");
	tape_add(pct ? L_PCT : L_NUM, cs.have_acc ? cs.op : 0, e);
	char out[64];
	const char *err = work(cs.have_acc ? cs.acc : "0", cs.have_acc ? cs.op : 0, e, pct, out, sizeof out);
	cs.entry[0] = 0;
	if (err) { fail(err); return -1; }
	snprintf(cs.acc, sizeof cs.acc, "%s", out);
	cs.have_acc = true;
	return 1;
}

int calc_key(int k) {
	int added = 0;
	if ((k >= '0' && k <= '9') || k == '.') {
		fresh();
		char *e = cs.entry;
		size_t l = strlen(e);
		if (k == '.') {
			if (strchr(e, '.')) return 0;
			if (!l || !strcmp(e, "-")) strcat(e, "0");
			strcat(e, ".");
			return 0;
		}
		if (digits_in(e) >= DIGITS || l >= sizeof cs.entry - 2) return 0;
		const char *d = e[0] == '-' ? e + 1 : e;
		if (!strcmp(d, "0")) e[strlen(e) - 1] = 0; // (0 then 5 is 5)
		l = strlen(e);
		e[l] = (char)k;
		e[l + 1] = 0;
		return 0;
	}
	switch (k) {
	case 'B': // backspace: what's typed, a character at a time
		if (cs.entry[0]) {
			cs.entry[strlen(cs.entry) - 1] = 0;
			if (!strcmp(cs.entry, "-")) cs.entry[0] = 0;
		}
		return 0;
	case 'N': // plus or minus: what's typed; or after a sum, its result, to start the next with
		if (cs.done) {
			char s[64];
			fmt_value(cs.acc, s, sizeof s);
			mpd_t *v = num(cs.acc), *r = mpd_qnew();
			uint32_t st = 0;
			if (shown(v, r)) { // (the result as it's shown, as if it had been typed)
				char *p = mpd_qformat(r, "f", &ctx, &st);
				reset();
				if (p) { snprintf(cs.entry, sizeof cs.entry, "%s", p); mpd_free(p); }
			}
			mpd_del(v);
			mpd_del(r);
			if (!cs.entry[0]) return 0;
		}
		if (cs.entry[0] == '-') memmove(cs.entry, cs.entry + 1, strlen(cs.entry));
		else if (strlen(cs.entry) < sizeof cs.entry - 2) { memmove(cs.entry + 1, cs.entry, strlen(cs.entry) + 1); cs.entry[0] = '-'; }
		return 0;
	case '+': case '-': case '*': case '/':
		if (cs.entry[0]) {
			int r = take_entry(false);
			if (r < 0) return 2;
			added += r;
		} else if (!cs.have_acc) {
			return 0; // (nothing to work on yet)
		}
		cs.op = (char)k; // (pressed again: the other operator instead)
		cs.done = false;
		return added;
	case '=': case '%':
		if (cs.done) return 0;
		if (cs.entry[0]) {
			int r = take_entry(k == '%');
			if (r < 0) return 2;
			added += r;
		} else if (!cs.have_acc || k == '%') {
			return 0;
		}
		// (= with nothing typed after an operator: the total as it is)
		added += tape_add(L_RESULT, '=', cs.acc);
		cs.op = 0;
		cs.done = true;
		return added;
	case 'C': // AC: the sum being done is dropped (said so on the tape, if it was on it)
		if (cs.have_acc && !cs.done) added = tape_add(L_CLEARED, 0, "");
		reset();
		return added;
	}
	return 0;
}

void calc_use(const char *val) {
	mpd_t *v = num(val), *r = mpd_qnew();
	uint32_t st = 0;
	if (shown(v, r)) {
		char *p = mpd_qformat(r, "f", &ctx, &st);
		if (p) {
			if (cs.done || !cs.have_acc) reset(); // (a new sum, starting with it)
			snprintf(cs.entry, sizeof cs.entry, "%s", p);
			mpd_free(p);
		}
	}
	mpd_del(v);
	mpd_del(r);
}

int results_total(char *shown_out, size_t n, char *full, size_t fn) {
	int count = 0;
	uint32_t st = 0;
	mpd_t *sum = num("0");
	for (int i = 0; i < n_tape; i++) {
		if (tape[i].kind != L_RESULT) continue;
		mpd_t *v = num(tape[i].val);
		mpd_qadd(sum, sum, v, &ctx, &st);
		mpd_del(v);
		count++;
	}
	mpd_t *r = mpd_qnew();
	if (!shown(sum, r)) count = 0; // (too big to show: none)
	else {
		if (shown_out) fmt_value_of(sum, shown_out, n);
		if (full) tostr(sum, full, fn);
	}
	mpd_del(r);
	mpd_del(sum);
	return count;
}

/* ---- calculator --check ---- */

static int check_one(const char *keys, const char *want) {
	reset();
	n_tape = 0;
	for (const char *k = keys; *k; k++) calc_key(*k);
	char got[96] = "";
	if (n_tape && tape[n_tape - 1].kind == L_ERROR) snprintf(got, sizeof got, "E:%s", tape[n_tape - 1].val);
	else if (cs.done) fmt_value(cs.acc, got, sizeof got);
	else fmt_typed(cs.entry, got, sizeof got);
	if (strcmp(got, want)) { printf("FAIL %s: got %s, wanted %s\n", keys, got, want); return 1; }
	return 0;
}

int calc_check(void) {
	static const char *cases[][2] = {
		{ "0.1+0.2=", "0.3" },
		{ "1250.00+340.50=", "1,590.50" },
		{ "1/3=", "0.333333333333" },
		{ "2/3=", "0.666666666667" },
		{ "1/3*3=", "1" },
		{ "200+10%", "220" },
		{ "200-10%", "180" },
		{ "50*10%", "5" },
		{ "50/10%", "500" },
		{ "10%", "0.1" },
		{ "17.5%", "0.175" },
		{ "5/0=", "E:div0" },
		{ "0/0=", "E:div0" },
		{ "999999999999*10=", "E:big" },
		{ "999999999999+1=", "E:big" },
		{ "999999999999=", "999,999,999,999" },
		{ "2+3*4=", "20" },
		{ "12*3=*2=", "72" },
		{ "12*3=5", "5" },
		{ "7=", "7" },
		{ "5+=", "5" },
		{ "5+-3=", "2" },
		{ "1.5*2=", "3" },
		{ "1.50*2=", "3.00" },
		{ "0.1*0.1=", "0.01" },
		{ "10/4=", "2.5" },
		{ "10.00/4=", "2.50" },
		{ "5N+3=", "\xe2\x88\x92" "2" },
		{ "3-5=", "\xe2\x88\x92" "2" },
		{ "123B=", "12" },
		{ "1234567.5", "1,234,567.5" },
		{ "0005", "5" },
		{ "..5", "0.5" },
		{ "1234567890123", "123,456,789,012" },
		{ "1.5-1.5=", "0" },
		{ "1.50-1.50=", "0.00" },
		{ "0.000001*0.000001=", "0.000000000001" },
		{ "0.000001*0.0000001=", "0" },
		{ "12*3=N", "\xe2\x88\x92" "36" },
		{ "12*3=N+40=", "4" },
		{ "100/7=", "14.2857142857" },
		{ "9876543210.55*10=", "98,765,432,105.5" },
		{ "1234567890.25*100=", "123,456,789,025" },
		{ "0.1/3=", "0.033333333333" },
	};
	int bad = 0;
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) bad += check_one(cases[i][0], cases[i][1]);
	// the tape: what a sum puts on it
	reset(); n_tape = 0;
	for (const char *k = "200+10%"; *k; k++) calc_key(*k);
	if (n_tape != 3 || tape[0].kind != L_NUM || tape[1].kind != L_PCT || tape[1].op != '+' || tape[2].kind != L_RESULT) { printf("FAIL tape of 200+10%%\n"); bad++; }
	reset(); n_tape = 0;
	for (const char *k = "5+3C"; *k; k++) calc_key(*k);
	if (n_tape != 2 || tape[1].kind != L_CLEARED) { printf("FAIL tape of 5+3 AC\n"); bad++; }
	reset(); n_tape = 0;
	for (const char *k = "1250.00+340.50=12*3=0.1+0.2="; *k; k++) calc_key(*k);
	char tot[96];
	if (results_total(tot, sizeof tot, NULL, 0) != 3 || strcmp(tot, "1,626.80")) { printf("FAIL total: %s\n", tot); bad++; }
	reset(); n_tape = 0;
	printf("%s: %zu sums\n", bad ? "FAILED" : "ok", sizeof cases / sizeof cases[0]);
	return bad ? 1 : 0;
}
