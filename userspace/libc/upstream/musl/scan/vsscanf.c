#include <stdlib.h>
#include <stdarg.h>
#include <ctype.h>
#include <wchar.h>
#include <wctype.h>
#include <limits.h>
#include <string.h>
#include <stdint.h>

#include "scan_impl.h"
#include "../../../wide_encode.h"
#include "../../../scan_internal.h"

#define SIZE_hh -2
#define SIZE_h  -1
#define SIZE_def 0
#define SIZE_l   1
#define SIZE_L   2
#define SIZE_ll  3

static void store_int(void *dest, int size, unsigned long long i)
{
	if (!dest) return;
	switch (size) {
	case SIZE_hh:
		*(char *)dest = i;
		break;
	case SIZE_h:
		*(short *)dest = i;
		break;
	case SIZE_def:
		*(int *)dest = i;
		break;
	case SIZE_l:
		*(long *)dest = i;
		break;
	case SIZE_ll:
		*(long long *)dest = i;
		break;
	}
}

static void *arg_n(va_list ap, unsigned int n)
{
	void *p;
	unsigned int i;
	va_list ap2;
	va_copy(ap2, ap);
	for (i=n; i>1; i--) va_arg(ap2, void *);
	p = va_arg(ap2, void *);
	va_end(ap2);
	return p;
}

static inline unsigned unit(const void* format, size_t at, int wide)
{
	return wide ? ((const wchar_t*)format)[at] : ((const unsigned char*)format)[at];
}

static inline int space(int value, int wide)
{
	return value >= 0 && (wide ? iswspace(value) : isspace(value));
}

struct WideSet {
	const wchar_t *first, *end;
	int inverted;
};

static const wchar_t *wide_set(struct WideSet *set, const wchar_t *text)
{
	set->inverted = *text == L'^';
	text += set->inverted;
	set->first = text;
	if (*text == L']') ++text; // A leading right bracket is a member.
	while (*text && *text != L']') ++text;
	set->end = text;
	return *text ? text : NULL;
}

static int wide_member(const struct WideSet *set, wchar_t value)
{
	for (const wchar_t *p=set->first; p<set->end;) {
		const wchar_t first = *p++;
		if (set->end-p >= 2 && *p == L'-' && first <= p[1]) {
			if (value >= first && value <= p[1]) return !set->inverted;
			p += 2;
		} else if (value == first) return !set->inverted;
	}
	return set->inverted;
}

static int grow_field(unsigned char **data, size_t *capacity, size_t needed)
{
	if (needed <= *capacity) return 1;
	const size_t next = *capacity > SIZE_MAX / 2 ? needed : 2 * *capacity;
	const size_t size = next >= needed ? next : needed;
	void *block = realloc(*data, size);
	if (!block) return 0;
	*data = block;
	*capacity = size;
	return 1;
}

// The width counts input scalars. Only the destination byte count can grow by
// up to four per scalar. Allocation is published on a successful match.
static int scan_wide_text(ScanInput *f, int conversion, int width, int wide_output,
                          void *dest, int allocate, const struct WideSet *set, int utf8)
{
	const size_t terminator = conversion=='c' ? 0 : wide_output ? sizeof(wchar_t) : 1;
	unsigned char *data = allocate ? NULL : dest;
	size_t used = 0, capacity = 0;
	int value;
	while ((value = shgetc(f)) >= 0) {
		if (conversion=='s' && iswspace(value)) break;
		if (conversion=='[' && !wide_member(set, value)) break;
		const wchar_t scalar = value;
		char encoded[4];
		const int bytes = wide_output ? (int)sizeof(scalar) :
		    tunix_encode_scalar(encoded, value, utf8);
		if (bytes < 0) goto failure;
		if (dest) {
			if (used > SIZE_MAX-(size_t)bytes-terminator) {
				errno = EOVERFLOW;
				goto failure;
			}
			if (allocate && !grow_field(&data, &capacity, used+bytes+terminator))
				goto failure;
			memcpy(data+used, wide_output ? (const void*)&scalar : encoded, bytes);
			used += bytes;
		}
	}
	shunget(f);
	if (f->failed) goto failure;
	if (!shcnt(f) || (conversion=='c' && shcnt(f)!=(size_t)width)) {
		if (allocate) free(data);
		return 0;
	}
	if (dest && terminator) memset(data+used, 0, terminator);
	if (allocate) {
		if (wide_output) *(wchar_t**)dest = (wchar_t*)data;
		else *(char**)dest = (char*)data;
	}
	return 1;

failure:
	if (allocate) free(data);
	return -1;
}

static inline __attribute__((always_inline)) int
scan_string(ScanInput *restrict f, const void *restrict fmt, va_list ap, int wide, int utf8)
{
	int width;
	int size;
	int alloc = 0;
	int base;
	size_t p;
	int c, t;
	char *s = NULL;
	wchar_t *wcs = NULL;
	mbstate_t st;
	void *dest=NULL;
	int invert;
	int matches=0;
	unsigned long long x;
	long double y;
	off_t pos = 0;
	unsigned char scanset[257];
	size_t i, k;
	wchar_t wc;

/* The string cursor is private to this call; it has no stream lock. */

	for (p=0; unit(fmt, p, wide); p++) {

		alloc = 0;
		unsigned ch = unit(fmt, p, wide);

		if (space(ch, wide)) {
			while (space(unit(fmt, p+1, wide), wide)) p++;
			shlim(f, 0);
			while (space(shgetc(f), wide));
			if (f->failed) goto input_fail;
			shunget(f);
			pos += shcnt(f);
			continue;
		}
		if (ch != '%' || unit(fmt, p+1, wide) == '%') {
			shlim(f, 0);
			if (ch == '%') {
				p++;
				while (space((c=shgetc(f)), wide));
			} else {
				c = shgetc(f);
			}
			if (c!=(int)ch) {
				shunget(f);
				if (c<0) goto input_fail;
				goto match_fail;
			}
			pos += shcnt(f);
			continue;
		}

		ch = unit(fmt, ++p, wide);
		if (!ch) goto fmt_fail;
		if (ch=='*') {
			dest = 0; p++;
		} else if (ch-'0'<10 && unit(fmt, p+1, wide)=='$') {
			if (ch=='0') goto fmt_fail;
			dest = arg_n(ap, ch-'0'); p+=2;
		} else {
			dest = va_arg(ap, void *);
		}

		const size_t width_start = p;
		for (width=0; (ch=unit(fmt, p, wide))-'0'<10; p++) {
			if (width > (INT_MAX-(int)(ch-'0'))/10) {
				errno = EOVERFLOW;
				goto fmt_fail;
			}
			width = 10*width + (ch-'0');
		}
		if (!width && p!=width_start) goto fmt_fail;

		if (ch=='m') {
			wcs = 0;
			s = 0;
			alloc = !!dest;
			p++;
		} else {
			alloc = 0;
		}

		size = SIZE_def;
		switch (unit(fmt, p, wide)) {
		case 'h':
			p++;
			if (unit(fmt, p, wide) == 'h') p++, size = SIZE_hh;
			else size = SIZE_h;
			break;
		case 'l':
			p++;
			if (unit(fmt, p, wide) == 'l') p++, size = SIZE_ll;
			else size = SIZE_l;
			break;
		case 'j':
			p++;
			size = SIZE_ll;
			break;
		case 'z':
		case 't':
			p++;
			size = SIZE_l;
			break;
		case 'L':
			p++;
			size = SIZE_L;
			break;
		}

		t = unit(fmt, p, wide);
		switch (t) {
		case 'd': case 'i': case 'o': case 'u': case 'x':
		case 'a': case 'e': case 'f': case 'g':
		case 'A': case 'E': case 'F': case 'G': case 'X':
		case 's': case 'c': case '[':
		case 'S': case 'C':
		case 'p': case 'n':
			break;
		default:
			goto fmt_fail;
		}

		/* C or S */
		if ((t&0x2f) == 3) {
			t |= 32;
			size = SIZE_l;
		}
		if (alloc && t!='c' && t!='s' && t!='[') goto fmt_fail;

		switch (t) {
		case 'c':
			if (width < 1) width = 1;
		case '[':
			break;
		case 'n':
			store_int(dest, size, pos);
			/* do not increment match count, etc! */
			continue;
		default:
			shlim(f, 0);
			while (space(shgetc(f), wide));
			if (f->failed) goto input_fail;
			shunget(f);
			pos += shcnt(f);
		}

		shlim(f, width);
		if (shgetc(f) < 0) goto input_fail;
		shunget(f);
		if (wide && (t=='c' || t=='s' || t=='[')) {
			struct WideSet set = {0};
			if (t=='[') {
				const wchar_t *begin = fmt;
				const wchar_t *end = wide_set(&set, begin+p+1);
				if (!end) goto fmt_fail;
				p = end-begin;
			}
			const int result = scan_wide_text(f, t, width, size==SIZE_l, dest, alloc, &set, utf8);
			if (result < 0) goto input_fail;
			if (!result) goto match_fail;
			pos += shcnt(f);
			if (dest) matches++;
			continue;
		}

		switch (t) {
		case 's':
		case 'c':
		case '[':
			if (t == 'c' || t == 's') {
				memset(scanset, -1, sizeof scanset);
				scanset[0] = 0;
				if (t == 's') {
					scanset[1+'\t'] = 0;
					scanset[1+'\n'] = 0;
					scanset[1+'\v'] = 0;
					scanset[1+'\f'] = 0;
					scanset[1+'\r'] = 0;
					scanset[1+' '] = 0;
				}
			} else {
				const unsigned char* pattern = fmt;
				if (pattern[++p] == '^') p++, invert = 1;
				else invert = 0;
				memset(scanset, invert, sizeof scanset);
				scanset[0] = 0;
				if (pattern[p] == '-' || pattern[p] == ']')
					scanset[1+pattern[p++]] = 1-invert;
				for (; pattern[p] != ']'; p++) {
					if (!pattern[p]) goto fmt_fail;
					if (pattern[p]=='-' && pattern[p+1] && pattern[p+1] != ']') {
						c = pattern[p++-1];
						for (; c<pattern[p]; c++)
							scanset[1+c] = 1-invert;
					}
					scanset[1+pattern[p]] = 1-invert;
				}
			}
			wcs = 0;
			s = 0;
			i = 0;
			k = t=='c' ? width+1U : 31;
			if (size == SIZE_l) {
				if (alloc) {
					wcs = malloc(k*sizeof(wchar_t));
					if (!wcs) goto alloc_fail;
				} else {
					wcs = dest;
				}
				st = (mbstate_t){0};
				while (scanset[(c=shgetc(f))+1]) {
					switch (mbrtowc(&wc, &(char){c}, 1, &st)) {
					case -1:
						goto input_fail;
					case -2:
						continue;
					}
					if (wcs) wcs[i++] = wc;
					if (alloc && i==k) {
						k+=k+1;
						wchar_t *tmp = realloc(wcs, k*sizeof(wchar_t));
						if (!tmp) goto alloc_fail;
						wcs = tmp;
					}
				}
				if (!mbsinit(&st)) goto input_fail;
			} else if (alloc) {
				s = malloc(k);
				if (!s) goto alloc_fail;
				while (scanset[(c=shgetc(f))+1]) {
					s[i++] = c;
					if (i==k) {
						k+=k+1;
						char *tmp = realloc(s, k);
						if (!tmp) goto alloc_fail;
						s = tmp;
					}
				}
			} else if ((s = dest)) {
				while (scanset[(c=shgetc(f))+1])
					s[i++] = c;
			} else {
				while (scanset[(c=shgetc(f))+1]);
			}
			shunget(f);
			if (!shcnt(f)) goto match_fail;
			if (t == 'c' && shcnt(f) != width) goto match_fail;
			if (alloc) {
				if (size == SIZE_l) *(wchar_t **)dest = wcs;
				else *(char **)dest = s;
			}
			if (t != 'c') {
				if (wcs) wcs[i] = 0;
				if (s) s[i] = 0;
			}
			break;
		case 'p':
		case 'X':
		case 'x':
			base = 16;
			goto int_common;
		case 'o':
			base = 8;
			goto int_common;
		case 'd':
		case 'u':
			base = 10;
			goto int_common;
		case 'i':
			base = 0;
		int_common:
			f->ascii = wide;
			x = __tunix_intscan(f, base, 0, ULLONG_MAX);
			f->ascii = 0;
			if (f->failed) goto input_fail;
			if (!shcnt(f)) goto match_fail;
			if (t=='p' && dest) *(void **)dest = (void *)(uintptr_t)x;
			else store_int(dest, size, x);
			break;
		case 'a': case 'A':
		case 'e': case 'E':
		case 'f': case 'F':
		case 'g': case 'G':
			f->ascii = wide;
			y = __tunix_floatscan(f, size, 0);
			f->ascii = 0;
			if (f->failed) goto input_fail;
			if (!shcnt(f)) goto match_fail;
			if (dest) switch (size) {
			case SIZE_def:
				*(float *)dest = y;
				break;
			case SIZE_l:
				*(double *)dest = y;
				break;
			case SIZE_L:
				*(long double *)dest = y;
				break;
			}
			break;
		}

		pos += shcnt(f);
		if (dest) matches++;
	}
	if (f->failed) goto input_fail;
	if (0) {
fmt_fail:
alloc_fail:
input_fail:
		if (!matches) matches--;
match_fail:
		if (alloc) {
			free(s);
			free(wcs);
		}
	}
	return matches;
}



/* Tunix string adapter: no allocation or input copies for ordinary fields. */
int vsscanf(const char *restrict text, const char *restrict format, va_list args)
{
    ScanInput input = {.text = (const unsigned char *)text, .scanning = 1};
    return scan_string(&input, format, args, 0, 0);
}

int sscanf(const char *restrict text, const char *restrict format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsscanf(text, format, args);
    va_end(args);
    return result;
}

/* Native FILE adapter shares the parser and bounded field arithmetic. Numeric
 * scanf uses pok=0, so one-character pushback is sufficient (unlike strtod). */
int __tunix_scan_stream(void *context, int (*get)(void *), void (*put_back)(void *, int),
                        const char *format, va_list args)
{
    ScanInput input = {.scanning = 1, .context = context, .get = get, .put_back = put_back};
    return scan_string(&input, format, args, 0, 0);
}

struct WideStream {
    void *context;
    int (*get)(void *);
    int held;
};

static int get_wstream(void *context)
{
    struct WideStream *stream = context;
    if (stream->held < 0) return stream->get(stream->context);
    const int value = stream->held;
    stream->held = -1;
    return value;
}

static void unget_wstream(void *context, int value)
{
    ((struct WideStream*)context)->held = value;
}

int __tunix_scan_wstream(void *context, int (*get)(void *), void (*put_back)(void *, int),
                         const wchar_t *format, int utf8, va_list args)
{
    // Peeks between directives stay decoded. Only the final unread scalar
    // crosses back into FILE pushback, under the caller's stream lock.
    struct WideStream stream = {context, get, -1};
    ScanInput input = {.scanning = 1, .context = &stream, .get = get_wstream,
                       .put_back = unget_wstream};
    const int result = scan_string(&input, format, args, 1, utf8);
    if (stream.held >= 0) put_back(context, stream.held);
    return result;
}

static int get_wstring(void *context)
{
    const wchar_t **text = context;
    unsigned value = **text;
    if (!value) return -1;
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
        errno = EILSEQ;
        return -2;
    }
    ++*text;
    return value;
}

static void unget_wstring(void *context, int value)
{
    (void)value;
    --*(const wchar_t**)context;
}

int __tunix_scan_wstring(const wchar_t *text, const wchar_t *format, int utf8, va_list args)
{
    ScanInput input = {.scanning = 1, .context = &text, .get = get_wstring,
                       .put_back = unget_wstring};
    return scan_string(&input, format, args, 1, utf8);
}
