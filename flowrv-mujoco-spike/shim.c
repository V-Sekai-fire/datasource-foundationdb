// Freestanding libc/libstdc++ shim for the MuJoCo FlowRV guest. Covers exactly the symbols the
// cube mj_step link pulled in. Math (sin/cos/exp/pow/atan2) comes from the static glibc libm.a;
// sqrt is the FSQRT.D intrinsic. Everything here is pure-compute — no syscalls.
typedef unsigned long size_t;

// ---- aligned bump allocator (shares the heap with main_spike.c's malloc via a second arena) ----
#define SHEAP (8u * 1024u * 1024u)
static unsigned char s_heap[SHEAP];
static size_t s_off = 0;
void* aligned_alloc(size_t align, size_t n) {
	if (align < 16)
		align = 16;
	s_off = (s_off + (align - 1)) & ~(align - 1);
	if (s_off + n > SHEAP)
		return 0;
	void* p = &s_heap[s_off];
	s_off += n;
	return p;
}

// ---- string/mem/ctype ----
size_t strlen(const char* s) {
	const char* p = s;
	while (*p)
		p++;
	return (size_t)(p - s);
}
char* strchr(const char* s, int c) {
	for (; *s; s++)
		if (*s == (char)c)
			return (char*)s;
	return (c == 0) ? (char*)s : 0;
}
int bcmp(const void* a, const void* b, size_t n) {
	const unsigned char *x = a, *y = b;
	while (n--)
		if (*x++ != *y++)
			return 1;
	return 0;
}
int isalnum(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

double sqrt(double x) { return __builtin_sqrt(x); }

// ---- a minimal vsnprintf/snprintf: enough for MuJoCo's name + error formatting -----------------
#include <stdarg.h>
static void putc_buf(char* buf, size_t cap, size_t* pos, char c) {
	if (*pos + 1 < cap)
		buf[*pos] = c;
	(*pos)++;
}
static void put_str(char* b, size_t cap, size_t* pos, const char* s) {
	while (*s)
		putc_buf(b, cap, pos, *s++);
}
static void put_ulong(char* b, size_t cap, size_t* pos, unsigned long v, int base, int upper) {
	char tmp[32];
	int n = 0;
	const char* digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	if (v == 0)
		tmp[n++] = '0';
	while (v) {
		tmp[n++] = digs[v % base];
		v /= base;
	}
	while (n--)
		putc_buf(b, cap, pos, tmp[n]);
}
static void put_double(char* b, size_t cap, size_t* pos, double d, int prec) {
	if (prec < 0)
		prec = 6;
	if (d < 0) {
		putc_buf(b, cap, pos, '-');
		d = -d;
	}
	unsigned long ip = (unsigned long)d;
	put_ulong(b, cap, pos, ip, 10, 0);
	if (prec > 0) {
		putc_buf(b, cap, pos, '.');
		double frac = d - (double)ip;
		for (int i = 0; i < prec; i++) {
			frac *= 10.0;
			int dig = (int)frac;
			putc_buf(b, cap, pos, (char)('0' + dig));
			frac -= dig;
		}
	}
}
int vsnprintf(char* buf, size_t cap, const char* fmt, va_list ap) {
	size_t pos = 0;
	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			putc_buf(buf, cap, &pos, *fmt);
			continue;
		}
		fmt++;
		int prec = -1;
		while ((*fmt >= '0' && *fmt <= '9') || *fmt == '.' || *fmt == '-' || *fmt == '+' || *fmt == ' ' ||
		       *fmt == '#' || *fmt == 'l' || *fmt == 'h' || *fmt == 'z') {
			if (*fmt == '.') {
				fmt++;
				prec = 0;
				while (*fmt >= '0' && *fmt <= '9')
					prec = prec * 10 + (*fmt++ - '0');
				fmt--;
			}
			fmt++;
		}
		switch (*fmt) {
		case 'd':
		case 'i': {
			long v = va_arg(ap, int);
			if (v < 0) {
				putc_buf(buf, cap, &pos, '-');
				v = -v;
			}
			put_ulong(buf, cap, &pos, (unsigned long)v, 10, 0);
		} break;
		case 'u':
			put_ulong(buf, cap, &pos, (unsigned long)va_arg(ap, unsigned int), 10, 0);
			break;
		case 'x':
			put_ulong(buf, cap, &pos, (unsigned long)va_arg(ap, unsigned int), 16, 0);
			break;
		case 'X':
			put_ulong(buf, cap, &pos, (unsigned long)va_arg(ap, unsigned int), 16, 1);
			break;
		case 'p':
			put_str(buf, cap, &pos, "0x");
			put_ulong(buf, cap, &pos, (unsigned long)va_arg(ap, void*), 16, 0);
			break;
		case 's':
			put_str(buf, cap, &pos, va_arg(ap, const char*));
			break;
		case 'c':
			putc_buf(buf, cap, &pos, (char)va_arg(ap, int));
			break;
		case 'g':
		case 'f':
		case 'e':
			put_double(buf, cap, &pos, va_arg(ap, double), prec);
			break;
		case '%':
			putc_buf(buf, cap, &pos, '%');
			break;
		default:
			putc_buf(buf, cap, &pos, *fmt);
			break;
		}
	}
	if (cap)
		buf[pos < cap ? pos : cap - 1] = 0;
	return (int)pos;
}
int snprintf(char* buf, size_t cap, const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int r = vsnprintf(buf, cap, fmt, ap);
	va_end(ap);
	return r;
}

// ---- C++ runtime bits (single-threaded; new/delete over the main malloc) ----
extern void* malloc(size_t);
extern void free(void*);
void* _Znwm(size_t n) __asm__("_Znwm"); // operator new(size_t)
void* _Znwm(size_t n) { return malloc(n); }
void* _Znam(size_t n) __asm__("_Znam"); // operator new[](size_t)
void* _Znam(size_t n) { return malloc(n); }
void _ZdlPv(void* p) __asm__("_ZdlPv"); // operator delete(void*)
void _ZdlPv(void* p) { free(p); }
void _ZdlPvm(void* p, size_t s) __asm__("_ZdlPvm"); // sized delete
void _ZdlPvm(void* p, size_t s) {
	(void)s;
	free(p);
}
void _ZdaPv(void* p) __asm__("_ZdaPv"); // operator delete[](void*)
void _ZdaPv(void* p) { free(p); }
void _ZSt20__throw_length_errorPKc(const char* s) __asm__("_ZSt20__throw_length_errorPKc");
void _ZSt20__throw_length_errorPKc(const char* s) {
	(void)s;
	register unsigned long a0 asm("a0") = 0xDEAD5000UL;
	register unsigned long a7 asm("a7") = 1;
	asm volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
	for (;;) {
	}
}
int __cxa_guard_acquire(long* g) { return *(volatile char*)g == 0; }
void __cxa_guard_release(long* g) { *(volatile char*)g = 1; }
void __cxa_guard_abort(long* g) { (void)g; }
