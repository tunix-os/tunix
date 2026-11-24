#include "format_impl.h"

/* Some useful macros */

#define MAX(a,b) ((a)>(b) ? (a) : (b))
#define MIN(a,b) ((a)<(b) ? (a) : (b))

/* Convenient bit representation for modifier flags, which all fall
 * within 31 codepoints of the space character. */

#define ALT_FORM   (1U<<'#'-' ')
#define ZERO_PAD   (1U<<'0'-' ')
#define LEFT_ADJ   (1U<<'-'-' ')
#define PAD_POS    (1U<<' '-' ')
#define MARK_POS   (1U<<'+'-' ')
#define GROUPED    (1U<<'\''-' ')

#define FLAGMASK (ALT_FORM|ZERO_PAD|LEFT_ADJ|PAD_POS|MARK_POS|GROUPED)

/* State machine to accept length modifiers + conversion specifiers.
 * Result is 0 on failure, or an argument type to pop on success. */

enum {
	BARE, LPRE, LLPRE, HPRE, HHPRE, BIGLPRE,
	ZTPRE, JPRE,
	STOP,
	PTR, INT, UINT, ULLONG,
	LONG, ULONG,
	SHORT, USHORT, CHAR, UCHAR,
	LLONG, SIZET, IMAX, UMAX, PDIFF, UIPTR,
	DBL, LDBL,
	NOARG,
	MAXSTATE
};

#define S(x) [(x)-'A']

static const unsigned char states[]['z'-'A'+1] = {
	{ /* 0: bare types */
		S('d') = INT, S('i') = INT,
		S('o') = UINT, S('u') = UINT, S('x') = UINT, S('X') = UINT,
		S('e') = DBL, S('f') = DBL, S('g') = DBL, S('a') = DBL,
		S('E') = DBL, S('F') = DBL, S('G') = DBL, S('A') = DBL,
		S('c') = INT, S('C') = UINT,
		S('s') = PTR, S('S') = PTR, S('p') = UIPTR, S('n') = PTR,
		S('m') = NOARG,
		S('l') = LPRE, S('h') = HPRE, S('L') = BIGLPRE,
		S('z') = ZTPRE, S('j') = JPRE, S('t') = ZTPRE,
	}, { /* 1: l-prefixed */
		S('d') = LONG, S('i') = LONG,
		S('o') = ULONG, S('u') = ULONG, S('x') = ULONG, S('X') = ULONG,
		S('e') = DBL, S('f') = DBL, S('g') = DBL, S('a') = DBL,
		S('E') = DBL, S('F') = DBL, S('G') = DBL, S('A') = DBL,
		S('c') = UINT, S('s') = PTR, S('n') = PTR,
		S('l') = LLPRE,
	}, { /* 2: ll-prefixed */
		S('d') = LLONG, S('i') = LLONG,
		S('o') = ULLONG, S('u') = ULLONG,
		S('x') = ULLONG, S('X') = ULLONG,
		S('n') = PTR,
	}, { /* 3: h-prefixed */
		S('d') = SHORT, S('i') = SHORT,
		S('o') = USHORT, S('u') = USHORT,
		S('x') = USHORT, S('X') = USHORT,
		S('n') = PTR,
		S('h') = HHPRE,
	}, { /* 4: hh-prefixed */
		S('d') = CHAR, S('i') = CHAR,
		S('o') = UCHAR, S('u') = UCHAR,
		S('x') = UCHAR, S('X') = UCHAR,
		S('n') = PTR,
	}, { /* 5: L-prefixed */
		S('e') = LDBL, S('f') = LDBL, S('g') = LDBL, S('a') = LDBL,
		S('E') = LDBL, S('F') = LDBL, S('G') = LDBL, S('A') = LDBL,
		S('n') = PTR,
	}, { /* 6: z- or t-prefixed (assumed to be same size) */
		S('d') = PDIFF, S('i') = PDIFF,
		S('o') = SIZET, S('u') = SIZET,
		S('x') = SIZET, S('X') = SIZET,
		S('n') = PTR,
	}, { /* 7: j-prefixed */
		S('d') = IMAX, S('i') = IMAX,
		S('o') = UMAX, S('u') = UMAX,
		S('x') = UMAX, S('X') = UMAX,
		S('n') = PTR,
	}
};

#define OOB(x) ((unsigned)(x)-'A' > 'z'-'A')

union arg
{
	uintmax_t i;
	long double f;
	void *p;
};

static void pop_arg(union arg *arg, int type, va_list *ap)
{
	switch (type) {
	       case PTR:	arg->p = va_arg(*ap, void *);
	break; case INT:	arg->i = va_arg(*ap, int);
	break; case UINT:	arg->i = va_arg(*ap, unsigned int);
	break; case LONG:	arg->i = va_arg(*ap, long);
	break; case ULONG:	arg->i = va_arg(*ap, unsigned long);
	break; case ULLONG:	arg->i = va_arg(*ap, unsigned long long);
	break; case SHORT:	arg->i = (short)va_arg(*ap, int);
	break; case USHORT:	arg->i = (unsigned short)va_arg(*ap, int);
	break; case CHAR:	arg->i = (signed char)va_arg(*ap, int);
	break; case UCHAR:	arg->i = (unsigned char)va_arg(*ap, int);
	break; case LLONG:	arg->i = va_arg(*ap, long long);
	break; case SIZET:	arg->i = va_arg(*ap, size_t);
	break; case IMAX:	arg->i = va_arg(*ap, intmax_t);
	break; case UMAX:	arg->i = va_arg(*ap, uintmax_t);
	break; case PDIFF:	arg->i = va_arg(*ap, ptrdiff_t);
	break; case UIPTR:	arg->i = (uintptr_t)va_arg(*ap, void *);
	break; case DBL:	arg->f = va_arg(*ap, double);
	break; case LDBL:	arg->f = va_arg(*ap, long double);
	}
}

static void out(FILE *f, const char *s, size_t l)
{
	if (!f->error && f->write(f->context, s, l)) f->error = 1;
}

static void pad(FILE *f, char c, int w, int l, int fl)
{
	char pad[256];
	if (f->error || fl & (LEFT_ADJ | ZERO_PAD) || l >= w) return;
	l = w - l;
	memset(pad, c, l>sizeof pad ? sizeof pad : l);
	for (; !f->error && l >= sizeof pad; l -= sizeof pad)
		out(f, pad, sizeof pad);
	out(f, pad, l);
}

static const char xdigits[] = {
	"0123456789ABCDEF"
};

static char *fmt_x(uintmax_t x, char *s, int lower)
{
	for (; x; x>>=4) *--s = xdigits[(x&15)]|lower;
	return s;
}

static char *fmt_o(uintmax_t x, char *s)
{
	for (; x; x>>=3) *--s = '0' + (x&7);
	return s;
}

static char *fmt_u(uintmax_t x, char *s)
{
	unsigned long y;
	for (   ; x>ULONG_MAX; x/=10) *--s = '0' + x%10;
	for (y=x;       y>=10; y/=10) *--s = '0' + y%10;
	if (y) *--s = '0' + y;
	return s;
}

/* Do not override this check. The floating point printing code below
 * depends on the float.h constants being right. If they are wrong, it
 * may overflow the stack. */
#if LDBL_MANT_DIG == 53
typedef char compiler_defines_long_double_incorrectly[9-(int)sizeof(long double)];
#endif

static int fmt_fp(FILE *f, long double y, int w, int p, int fl, int t, int ps)
{
	int max_mant_dig = (ps==BIGLPRE) ? LDBL_MANT_DIG : DBL_MANT_DIG;
	int max_exp = (ps==BIGLPRE) ? LDBL_MAX_EXP : DBL_MAX_EXP;
	/* One slot for 29 bits left of radix point, a slot for every 29-21=8
	 * bits right of the radix point, and one final zero slot. */
	int max_mant_slots = 1 + (max_mant_dig-29+7)/8 + 1;
	int max_exp_slots = (max_exp+max_mant_dig+28+8)/9;
	int bufsize = max_mant_slots + max_exp_slots;
	uint32_t big[bufsize];
	uint32_t *a, *d, *r, *z;
	int e2=0, e, i, j, l;
	char buf[9+LDBL_MANT_DIG/4], *s;
	const char *prefix="-0X+0X 0X-0x+0x 0x";
	int pl;
	char ebuf0[3*sizeof(int)], *ebuf=&ebuf0[3*sizeof(int)], *estr=ebuf;

	pl=1;
	if (signbit(y)) {
		y=-y;
	} else if (fl & MARK_POS) {
		prefix+=3;
	} else if (fl & PAD_POS) {
		prefix+=6;
	} else prefix++, pl=0;

	if (!isfinite(y)) {
		char *s = (t&32)?"inf":"INF";
		if (y!=y) s=(t&32)?"nan":"NAN";
		pad(f, ' ', w, 3+pl, fl&~ZERO_PAD);
		out(f, prefix, pl);
		out(f, s, 3);
		pad(f, ' ', w, 3+pl, fl^LEFT_ADJ);
		return MAX(w, 3+pl);
	}

	y = frexpl(y, &e2) * 2;
	if (y) e2--;

	if ((t|32)=='a') {
		if (t&32) prefix += 9;
		pl += 2;

		if (p>=0 && p<(LDBL_MANT_DIG-1+3)/4) {
			double round = scalbn(1, LDBL_MANT_DIG-1-(p*4));
			if (*prefix=='-') {
				y=-y;
				y-=round;
				y+=round;
				y=-y;
			} else {
				y+=round;
				y-=round;
			}
		}

		estr=fmt_u(e2<0 ? -e2 : e2, ebuf);
		if (estr==ebuf) *--estr='0';
		*--estr = (e2<0 ? '-' : '+');
		*--estr = t+('p'-'a');

		s=buf;
		do {
			int x=y;
			*s++=xdigits[x]|(t&32);
			y=16*(y-x);
			if (s-buf==1 && (y||p>0||(fl&ALT_FORM))) *s++='.';
		} while (y);

		if (p > INT_MAX-2-(ebuf-estr)-pl)
			return -1;
		if (p && s-buf-2 < p)
			l = (p+2) + (ebuf-estr);
		else
			l = (s-buf) + (ebuf-estr);

		pad(f, ' ', w, pl+l, fl);
		out(f, prefix, pl);
		pad(f, '0', w, pl+l, fl^ZERO_PAD);
		out(f, buf, s-buf);
		pad(f, '0', l-(ebuf-estr)-(s-buf), 0, 0);
		out(f, estr, ebuf-estr);
		pad(f, ' ', w, pl+l, fl^LEFT_ADJ);
		return MAX(w, pl+l);
	}
	if (p<0) p=6;

	if (y) y *= 0x1p28, e2-=28;

	if (e2<0) a=r=z=big;
	else a=r=z=big+sizeof(big)/sizeof(*big) - max_mant_slots - 1;

	do {
		*z = y;
		y = 1000000000*(y-*z++);
	} while (y);

	while (e2>0) {
		uint32_t carry=0;
		int sh=MIN(29,e2);
		for (d=z-1; d>=a; d--) {
			uint64_t x = ((uint64_t)*d<<sh)+carry;
			*d = x % 1000000000;
			carry = x / 1000000000;
		}
		if (carry) *--a = carry;
		while (z>a && !z[-1]) z--;
		e2-=sh;
	}
	while (e2<0) {
		uint32_t carry=0, *b;
		int sh=MIN(9,-e2), need=1+(p+LDBL_MANT_DIG/3U+8)/9;
		for (d=a; d<z; d++) {
			uint32_t rm = *d & (1<<sh)-1;
			*d = (*d>>sh) + carry;
			carry = (1000000000>>sh) * rm;
		}
		if (!*a) a++;
		if (carry) *z++ = carry;
		/* Avoid (slow!) computation past requested precision */
		b = (t|32)=='f' ? r : a;
		if (z-b > need) z = b+need;
		e2+=sh;
	}

	if (a<z) for (i=10, e=9*(r-a); *a>=i; i*=10, e++);
	else e=0;

	/* Perform rounding: j is precision after the radix (possibly neg) */
	j = p - ((t|32)!='f')*e - ((t|32)=='g' && p);
	if (j < 9*(z-r-1)) {
		uint32_t x;
		/* We avoid C's broken division of negative numbers */
		d = r + 1 + ((j+9*LDBL_MAX_EXP)/9 - LDBL_MAX_EXP);
		j += 9*LDBL_MAX_EXP;
		j %= 9;
		for (i=10, j++; j<9; i*=10, j++);
		x = *d % i;
		/* Are there any significant digits past j? */
		if (x || d+1!=z) {
			long double round = 2/LDBL_EPSILON;
			long double small;
			if ((*d/i & 1) || (i==1000000000 && d>a && (d[-1]&1)))
				round += 2;
			if (x<i/2) small=0x0.8p0;
			else if (x==i/2 && d+1==z) small=0x1.0p0;
			else small=0x1.8p0;
			if (pl && *prefix=='-') round*=-1, small*=-1;
			*d -= x;
			/* Decide whether to round by probing round+small */
			if (round+small != round) {
				*d = *d + i;
				while (*d > 999999999) {
					*d--=0;
					if (d<a) *--a=0;
					(*d)++;
				}
				for (i=10, e=9*(r-a); *a>=i; i*=10, e++);
			}
		}
		if (z>d+1) z=d+1;
	}
	for (; z>a && !z[-1]; z--);
	
	if ((t|32)=='g') {
		if (!p) p++;
		if (p>e && e>=-4) {
			t--;
			p-=e+1;
		} else {
			t-=2;
			p--;
		}
		if (!(fl&ALT_FORM)) {
			/* Count trailing zeros in last place */
			if (z>a && z[-1]) for (i=10, j=0; z[-1]%i==0; i*=10, j++);
			else j=9;
			if ((t|32)=='f')
				p = MIN(p,MAX(0,9*(z-r-1)-j));
			else
				p = MIN(p,MAX(0,9*(z-r-1)+e-j));
		}
	}
	if (p > INT_MAX-1-(p || (fl&ALT_FORM)))
		return -1;
	l = 1 + p + (p || (fl&ALT_FORM));
	if ((t|32)=='f') {
		if (e > INT_MAX-l) return -1;
		if (e>0) l+=e;
	} else {
		estr=fmt_u(e<0 ? -e : e, ebuf);
		while(ebuf-estr<2) *--estr='0';
		*--estr = (e<0 ? '-' : '+');
		*--estr = t;
		if (ebuf-estr > INT_MAX-l) return -1;
		l += ebuf-estr;
	}

	if (l > INT_MAX-pl) return -1;
	pad(f, ' ', w, pl+l, fl);
	out(f, prefix, pl);
	pad(f, '0', w, pl+l, fl^ZERO_PAD);

	if ((t|32)=='f') {
		if (a>r) a=r;
		for (d=a; d<=r; d++) {
			char *s = fmt_u(*d, buf+9);
			if (d!=a) while (s>buf) *--s='0';
			else if (s==buf+9) *--s='0';
			out(f, s, buf+9-s);
		}
		if (p || (fl&ALT_FORM)) out(f, ".", 1);
		for (; d<z && p>0; d++, p-=9) {
			char *s = fmt_u(*d, buf+9);
			while (s>buf) *--s='0';
			out(f, s, MIN(9,p));
		}
		pad(f, '0', p+9, 9, 0);
	} else {
		if (z<=a) z=a+1;
		for (d=a; d<z && p>=0; d++) {
			char *s = fmt_u(*d, buf+9);
			if (s==buf+9) *--s='0';
			if (d!=a) while (s>buf) *--s='0';
			else {
				out(f, s++, 1);
				if (p>0||(fl&ALT_FORM)) out(f, ".", 1);
			}
			out(f, s, MIN(buf+9-s, p));
			p -= buf+9-s;
		}
		pad(f, '0', p+18, 18, 0);
		out(f, estr, ebuf-estr);
	}

	pad(f, ' ', w, pl+l, fl^LEFT_ADJ);

	return MAX(w, pl+l);
}

static inline unsigned unit(const void *fmt, size_t pos, int wide)
{
	return wide ? ((const wchar_t *)fmt)[pos] : ((const unsigned char *)fmt)[pos];
}

static inline int digit(unsigned ch)
{
	return ch-'0' < 10;
}

static inline int getint(const void *fmt, size_t *pos, int wide)
{
	int value = 0;
	for (unsigned ch; digit(ch = unit(fmt, *pos, wide)); ++*pos) {
		if (value < 0 || value > (INT_MAX - (int)(ch-'0')) / 10)
			value = -1;
		else
			value = 10*value + (int)(ch-'0');
	}
	return value;
}

static void out_wide(FILE *f, struct tunix_wformat_sink *sink, const wchar_t *text, size_t count)
{
	if (!f->error && count && sink->write(sink->context, text, count)) f->error = 1;
}

/* Numeric formatting emits ASCII in both modes. Widen each small chunk in
 * the sink, so large padding and precision need no proportional allocation. */
static int widen_ascii(void *context, const char *text, size_t count)
{
	struct tunix_wformat_sink *sink = context;
	wchar_t buffer[64];
	while (count) {
		const size_t n = MIN(count, sizeof buffer / sizeof *buffer);
		for (size_t i=0; i<n; ++i) buffer[i] = (unsigned char)text[i];
		if (sink->write(sink->context, buffer, n)) return -1;
		text += n;
		count -= n;
	}
	return 0;
}

static int wide_text(FILE *f, struct tunix_wformat_sink *sink, int type, const union arg *arg,
                     int width, int precision, int remaining, unsigned flags)
{
	wchar_t scalar;
	const wchar_t *text;
	int count;
	const int limit = precision < 0 ? INT_MAX : precision;
	const char *multibyte = NULL;

	switch (type) {
	case 'c': {
		const char byte = (unsigned char)arg->i;
		// A single-byte conversion cannot consume continuation bytes.
		const char input[] = {byte, 0};
		if (sink->decode(sink->context, &scalar, input) < 0) return -1;
		text = &scalar;
		count = 1;
		break;
	}
	case 'C':
		scalar = arg->i;
		text = &scalar;
		count = 1;
		break;
	case 'S':
		text = arg->p ? arg->p : L"(null)";
		for (count=0; count<limit && text[count]; ++count);
		if (precision<0 && text[count]) goto overflow;
		break;
	default: {
		multibyte = type=='m' ? strerror(errno) : arg->p;
		if (!multibyte) multibyte = "(null)";
		const char *at = multibyte;
		for (count=0; count<limit && *at; ++count) {
			const int bytes = sink->decode(sink->context, &scalar, at);
			if (bytes < 0) return -1;
			at += bytes;
		}
		if (precision<0 && *at) goto overflow;
		text = NULL;
		break;
	}
	}

	const int length = MAX(width, count);
	if (length > remaining) goto overflow;
	flags &= ~ZERO_PAD;
	pad(f, ' ', width, count, flags);
	if (text) out_wide(f, sink, text, count);
	else {
		wchar_t buffer[64];
		for (int done=0; done<count && !f->error;) {
			const int n = MIN(count-done, (int)(sizeof buffer / sizeof *buffer));
			for (int i=0; i<n; ++i) {
				const int bytes = sink->decode(sink->context, buffer+i, multibyte);
				if (bytes < 0) return -1;
				multibyte += bytes;
			}
			out_wide(f, sink, buffer, n);
			done += n;
		}
	}
	pad(f, ' ', width, count, flags^LEFT_ADJ);
	return length;

overflow:
	errno = EOVERFLOW;
	return -1;
}

/* Specialize the parser for the two input element types. Numeric rendering
 * and argument extraction still use the same routines in both variants. */
static inline __attribute__((always_inline)) int
printf_core(FILE *f, struct tunix_wformat_sink *sink, const void *fmt, int wide, va_list *ap,
            union arg *nl_arg, int *nl_type, int positional)
{
	char *a, *z;
	size_t pos = 0;
	unsigned l10n=0, fl;
	int w, p, xp;
	union arg arg = {0};
	int argpos;
	unsigned st, ps;
	int cnt=0, l=0;
	size_t i;
	char buf[sizeof(uintmax_t)*3];
	const char *prefix;
	int t, pl;
	wchar_t wc[2];
	const wchar_t *ws;
	char mb[4];

	for (;;) {
		/* This error is only specified for snprintf, but since it's
		 * unspecified for other forms, do the same. Stop immediately
		 * on overflow; otherwise %n could produce wrong results. */
		if (l > INT_MAX - cnt) goto overflow;

		/* Update output count, end loop when fmt is exhausted */
		cnt += l;
		if (!unit(fmt, pos, wide)) break;

		/* Handle literal text and %% format specifiers */
		const size_t start = pos;
		unsigned ch;
		while ((ch = unit(fmt, pos, wide)) && ch != '%') ++pos;
		size_t literal = pos-start;
		while (unit(fmt, pos, wide)=='%' && unit(fmt, pos+1, wide)=='%') {
			++literal;
			pos += 2;
		}
		if (literal > (size_t)(INT_MAX-cnt)) goto overflow;
		l = literal;
		if (f && wide) out_wide(f, sink, (const wchar_t *)fmt+start, l);
		else if (f) out(f, (const char *)fmt+start, l);
		if (l) continue;

		++pos;
		ch = unit(fmt, pos, wide);
		if (digit(ch) && unit(fmt, pos+1, wide)=='$') {
			if (ch=='0' || (f && !positional)) goto inval;
			l10n=1;
			argpos = ch-'0';
			pos+=2;
		} else {
			argpos = -1;
		}

		/* Read modifier flags */
		for (fl=0; (ch = unit(fmt, pos, wide))-' '<32 && (FLAGMASK&(1U<<ch-' ')); pos++)
			fl |= 1U<<ch-' ';

		/* Read field width */
		if (ch=='*') {
			ch = unit(fmt, ++pos, wide);
			if (digit(ch) && unit(fmt, pos+1, wide)=='$') {
				if (ch=='0' || (f && !positional)) goto inval;
				l10n=1;
				if (!f) nl_type[ch-'0'] = INT, w = 0;
				else w = nl_arg[ch-'0'].i;
				pos+=2;
			} else if (!l10n && !positional) {
				w = f ? va_arg(*ap, int) : 0;
			} else goto inval;
			if (w==INT_MIN) goto overflow;
			if (w<0) fl|=LEFT_ADJ, w=-w;
		} else if ((w=getint(fmt, &pos, wide))<0) goto overflow;

		/* Read precision */
		p = -1;
		if (unit(fmt, pos, wide)=='.') {
			if (unit(fmt, ++pos, wide)=='*') {
				ch = unit(fmt, ++pos, wide);
				if (digit(ch) && unit(fmt, pos+1, wide)=='$') {
					if (ch=='0' || (f && !positional)) goto inval;
					l10n=1;
					if (!f) nl_type[ch-'0'] = INT, p = 0;
					else p = nl_arg[ch-'0'].i;
					pos+=2;
				} else if (!l10n && !positional) {
					p = f ? va_arg(*ap, int) : 0;
				} else goto inval;
			} else if ((p=getint(fmt, &pos, wide))<0) goto overflow;
		}
		xp = p>=0;

		/* Format specifier state machine */
		st=0;
		do {
			ch = unit(fmt, pos++, wide);
			if (OOB(ch)) goto inval;
			ps=st;
			st=states[st]S(ch);
		} while (st-1<STOP);
		if (!st) goto inval;

		/* Check validity of argument type (nl/normal) */
		if (st==NOARG) {
			if (argpos>=0) goto inval;
		} else {
			if (argpos>=0) {
				if (!f) nl_type[argpos]=st;
				else arg=nl_arg[argpos];
			} else if (l10n || positional) goto inval;
			else if (f) pop_arg(&arg, st, ap);
			else return 0;
		}

		if (!f) continue;

		/* Do not process any new directives once in error state. */
		if (f->error) return -1;

		z = buf + sizeof(buf);
		prefix = "-+   0X0x";
		pl = 0;
		t = ch;

		/* Transform ls,lc -> S,C */
		if (ps && (t&15)==3) t&=~32;

		/* - and 0 flags are mutually exclusive */
		if (fl & LEFT_ADJ) fl &= ~ZERO_PAD;

		if (wide && (t=='c' || t=='C' || t=='s' || t=='S' || t=='m')) {
			l = wide_text(f, sink, t, &arg, w, p, INT_MAX-cnt, fl);
			if (l<0) return -1;
			continue;
		}

		switch(t) {
		case 'n':
			switch(ps) {
			case BARE: *(int *)arg.p = cnt; break;
			case LPRE: *(long *)arg.p = cnt; break;
			case LLPRE: *(long long *)arg.p = cnt; break;
			case HPRE: *(short *)arg.p = cnt; break;
			case HHPRE: *(signed char *)arg.p = cnt; break;
			case ZTPRE: *(ptrdiff_t *)arg.p = cnt; break;
			case JPRE: *(intmax_t *)arg.p = cnt; break;
			}
			continue;
		case 'p':
			p = MAX(p, 2*sizeof(void*));
			t = 'x';
			fl |= ALT_FORM;
		case 'x': case 'X':
			a = fmt_x(arg.i, z, t&32);
			if (arg.i && (fl & ALT_FORM)) prefix+=(t>>4), pl=2;
			goto ifmt_tail;
		case 'o':
			a = fmt_o(arg.i, z);
			if ((fl&ALT_FORM) && p<z-a+1) p=z-a+1;
			goto ifmt_tail;
		case 'd': case 'i':
			pl=1;
			if (arg.i>INTMAX_MAX) {
				arg.i=-arg.i;
			} else if (fl & MARK_POS) {
				prefix++;
			} else if (fl & PAD_POS) {
				prefix+=2;
			} else pl=0;
		case 'u':
			a = fmt_u(arg.i, z);
		ifmt_tail:
			if (xp && p<0) goto overflow;
			if (xp) fl &= ~ZERO_PAD;
			if (!arg.i && !p) {
				a=z;
				break;
			}
			p = MAX(p, z-a + !arg.i);
			break;
		narrow_c:
		case 'c':
			*(a=z-(p=1))=arg.i;
			fl &= ~ZERO_PAD;
			break;
		case 'm':
			if (1) a = strerror(errno); else
		case 's':
			a = arg.p ? arg.p : "(null)";
			z = a + strnlen(a, p<0 ? INT_MAX : p);
			if (p<0 && *z) goto overflow;
			p = z-a;
			fl &= ~ZERO_PAD;
			break;
		case 'C':
			if (!arg.i) goto narrow_c;
			wc[0] = arg.i;
			wc[1] = 0;
			arg.p = wc;
			p = -1;
		case 'S': {
			const size_t limit = p < 0 ? INT_MAX : (size_t)p;
			ws = arg.p ? arg.p : L"(null)";
			const wchar_t *start = ws;
			/* Precision counts encoded bytes. Never include half a scalar. */
			for (i=0; i<limit && *ws; i+=l, ws++) {
				l = tunix_encode_scalar(mb, *ws, f->utf8);
				if (l<0) return -1;
				if ((size_t)l > limit-i) break;
			}
			if (p<0 && *ws) goto overflow;
			p = i;
			l = w>p ? w : p;
			if (l > INT_MAX-cnt) goto overflow;
			fl &= ~ZERO_PAD;
			pad(f, ' ', w, p, fl);
			for (const wchar_t *at=start; at<ws; at++) {
				const int bytes = tunix_encode_scalar(mb, *at, f->utf8);
				out(f, mb, bytes);
			}
			pad(f, ' ', w, p, fl^LEFT_ADJ);
			continue;
		}
		case 'e': case 'f': case 'g': case 'a':
		case 'E': case 'F': case 'G': case 'A':
			if (xp && p<0) goto overflow;
			l = fmt_fp(f, arg.f, w, p, fl, t, ps);
			if (l<0) goto overflow;
			continue;
		default:
			goto inval;
		}

		if (p < z-a) p = z-a;
		if (p > INT_MAX-pl) goto overflow;
		if (w < pl+p) w = pl+p;
		if (w > INT_MAX-cnt) goto overflow;

		pad(f, ' ', w, pl+p, fl);
		out(f, prefix, pl);
		pad(f, '0', w, pl+p, fl^ZERO_PAD);
		pad(f, '0', p, z-a, 0);
		out(f, a, z-a);
		pad(f, ' ', w, pl+p, fl^LEFT_ADJ);

		l = w;
	}

	if (f) return cnt;
	if (!l10n) return 0;

	for (i=1; i<=NL_ARGMAX && nl_type[i]; i++)
		pop_arg(nl_arg+i, nl_type[i], ap);
	for (; i<=NL_ARGMAX && !nl_type[i]; i++);
	if (i<=NL_ARGMAX) goto inval;
	return 1;

inval:
	errno = EINVAL;
	return -1;
overflow:
	errno = EOVERFLOW;
	return -1;
}

int __tunix_format(FILE *f, const char *fmt, va_list ap)
{
	va_list ap2;
	int nl_type[NL_ARGMAX+1] = {0};
	union arg nl_arg[NL_ARGMAX+1];
	va_copy(ap2, ap);
	const int positional = printf_core(0, 0, fmt, 0, &ap2, nl_arg, nl_type, 0);
	const int ret = positional < 0 ? -1 :
		printf_core(f, 0, fmt, 0, &ap2, nl_arg, nl_type, positional);
	va_end(ap2);
	return f->error ? -1 : ret;
}

int __tunix_wformat(struct tunix_wformat_sink *sink, const wchar_t *fmt, va_list ap)
{
	va_list copy;
	int nl_type[NL_ARGMAX+1] = {0};
	union arg nl_arg[NL_ARGMAX+1];
	FILE numeric = {sink, widen_ascii, 0, 0};
	if (sink->write_ascii) {
		numeric.context = sink->context;
		numeric.write = sink->write_ascii;
	}
	va_copy(copy, ap);
	const int positional = printf_core(0, 0, fmt, 1, &copy, nl_arg, nl_type, 0);
	const int ret = positional < 0 ? -1 :
		printf_core(&numeric, sink, fmt, 1, &copy, nl_arg, nl_type, positional);
	va_end(copy);
	return numeric.error ? -1 : ret;
}
