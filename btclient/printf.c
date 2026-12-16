// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * printf for btclient, in place of the C library's: what btconsole's sources ask of it (strings,
 * characters, integers, with widths and precisions) and no floating point. The C library's own
 * formats long doubles, which on a 32-bit machine without an FPU brings 128-bit soft-float
 * arithmetic with it: 25 KB there, a third of that elsewhere, for a %f nobody uses.
 *
 * A static link takes these before the library's. Conversions it doesn't know (%f, %e, %g, %a, %n,
 * wide characters) come out as they were written.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct out {
	char *buf;
	size_t cap, n;
};

static void put(struct out *o, char c)
{
	if (o->n + 1 < o->cap)
		o->buf[o->n] = c;
	o->n++;
}

static void pad(struct out *o, char c, int n)
{
	while (n-- > 0)
		put(o, c);
}

int vsnprintf(char *restrict buf, size_t cap, const char *restrict f, va_list ap)
{
	struct out o = { buf, cap, 0 };

	for (; *f; f++) {
		const char *start = f, *s;
		int left = 0, zero = 0, plus = 0, alt = 0, width = 0, prec = -1, lng = 0, neg = 0, base = 10, n, len;
		unsigned long long v;
		char tmp[24], c;

		if (*f != '%') {
			put(&o, *f);
			continue;
		}
		for (f++; *f == '-' || *f == '0' || *f == '+' || *f == ' ' || *f == '#'; f++) {
			left |= *f == '-';
			zero |= *f == '0';
			plus |= *f == '+';
			alt |= *f == '#';
		}
		if (*f == '*') {
			width = va_arg(ap, int);
			f++;
			if (width < 0) {
				left = 1;
				width = -width;
			}
		} else {
			for (; *f >= '0' && *f <= '9'; f++)
				width = width * 10 + (*f - '0');
		}
		if (*f == '.') {
			prec = 0;
			if (*++f == '*') {
				prec = va_arg(ap, int);
				f++;
			} else {
				for (; *f >= '0' && *f <= '9'; f++)
					prec = prec * 10 + (*f - '0');
			}
		}
		for (;; f++) {
			if (*f == 'l')
				lng++;
			else if (*f == 'z' || *f == 't')
				lng = sizeof(size_t) > sizeof(int);
			else if (*f == 'j')
				lng = 2;
			else if (*f != 'h')
				break;
		}
		c = *f;
		switch (c) {
		case '%':
			put(&o, '%');
			continue;
		case 'c':
			tmp[0] = (char)va_arg(ap, int);
			s = tmp;
			len = 1;
			break;
		case 's':
			s = va_arg(ap, const char *);
			if (!s)
				s = "(null)";
			for (len = 0; (prec < 0 || len < prec) && s[len]; len++)
				;
			break;
		case 'd':
		case 'i':
		case 'u':
		case 'x':
		case 'X':
		case 'o':
		case 'p':
			if (c == 'p') {
				v = (uintptr_t)va_arg(ap, void *);
			} else if (c == 'd' || c == 'i') {
				long long sv = lng >= 2 ? va_arg(ap, long long) : lng ? va_arg(ap, long) : va_arg(ap, int);

				neg = sv < 0;
				v = neg ? 0ULL - (unsigned long long)sv : (unsigned long long)sv;
			} else {
				v = lng >= 2 ? va_arg(ap, unsigned long long) : lng ? va_arg(ap, unsigned long) :
				    va_arg(ap, unsigned int);
			}
			if (alt && v && (c == 'x' || c == 'X'))
				alt = 2;
			base = c == 'o' ? 8 : c == 'x' || c == 'X' || c == 'p' ? 16 : 10;
			n = sizeof(tmp);
			do {
				tmp[--n] = (c == 'X' ? "0123456789ABCDEF" : "0123456789abcdef")[v % (unsigned)base];
				v /= (unsigned)base;
			} while (v);
			s = tmp + n;
			len = (int)sizeof(tmp) - n;
			/* the sign, the digits a precision asks for, zeros up to the width: the digits last */
			{
				int digits = prec > len ? prec : len, sign = c == 'p' || alt == 2 ? 2 : neg || plus;

				if (zero && !left && prec < 0 && width > digits + sign)
					digits = width - sign;
				if (!left)
					pad(&o, ' ', width - digits - sign);
				if (sign == 2) {
					put(&o, '0');
					put(&o, c == 'X' ? 'X' : 'x');
				} else if (sign) {
					put(&o, neg ? '-' : '+');
				}
				pad(&o, '0', digits - len);
				for (n = 0; n < len; n++)
					put(&o, s[n]);
				if (left)
					pad(&o, ' ', width - digits - sign);
			}
			continue;
		default:	/* not one of ours: as it was written */
			for (s = start; s <= f && *s; s++)
				put(&o, *s);
			if (!*f)
				f--;
			continue;
		}
		if (!left)
			pad(&o, ' ', width - len);
		for (n = 0; n < len; n++)
			put(&o, s[n]);
		if (left)
			pad(&o, ' ', width - len);
	}
	if (cap)
		buf[o.n < cap ? o.n : cap - 1] = 0;
	return (int)o.n;
}

int snprintf(char *restrict buf, size_t cap, const char *restrict f, ...)
{
	va_list ap;
	int n;

	va_start(ap, f);
	n = vsnprintf(buf, cap, f, ap);
	va_end(ap);
	return n;
}

int sprintf(char *restrict buf, const char *restrict f, ...)
{
	va_list ap;
	int n;

	va_start(ap, f);
	n = vsnprintf(buf, (size_t)-1 >> 1, f, ap);
	va_end(ap);
	return n;
}

/* A line of at most 2 KB at a time: what is longer is cut. */
int vfprintf(FILE *restrict out, const char *restrict f, va_list ap)
{
	char line[2048];
	int n = vsnprintf(line, sizeof(line), f, ap);

	if (n >= (int)sizeof(line))
		n = sizeof(line) - 1;
	return n > 0 && fwrite(line, 1, (size_t)n, out) != (size_t)n ? -1 : n;
}

int fprintf(FILE *restrict out, const char *restrict f, ...)
{
	va_list ap;
	int n;

	va_start(ap, f);
	n = vfprintf(out, f, ap);
	va_end(ap);
	return n;
}

int printf(const char *restrict f, ...)
{
	va_list ap;
	int n;

	va_start(ap, f);
	n = vfprintf(stdout, f, ap);
	va_end(ap);
	return n;
}
