// otgkeep: держит OTG-буст SYV690 включённым, если в порту очки XREAL.
// Freestanding, без libc: только syscall'ы aarch64.
typedef long i64;
typedef unsigned long u64;

#define SYS_close      57
#define SYS_openat     56
#define SYS_read       63
#define SYS_write      64
#define SYS_nanosleep  101
#define SYS_exit       93
#define SYS_clock_gettime 113

#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_APPEND 1024
#define O_TRUNC  512
#define O_CREAT  64

static inline long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	__asm__ volatile("svc #0"
			 : "+r"(x0)
			 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
			 : "memory");
	return x0;
}
#define sys(n, a, b, c, d, e, f) sys6(n, a, b, c, d, e, f)

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void bcopy(const char *s, char *d, long n) { for (long i = 0; i < n; i++) d[i] = s[i]; }

static unsigned udiv10(u64 v) { return (unsigned)(v / 10); }
static void utoa(u64 v, char *out, long *pos)
{
	char tmp[24]; int n = 0;
	if (!v) { out[(*pos)++] = '0'; return; }
	while (v) { tmp[n++] = '0' + (char)(v % 10); v /= 10; }
	while (n) out[(*pos)++] = tmp[--n];
}

static long now_ns(void)
{
	long ts[2];
	if (sys(SYS_clock_gettime, 1 /*CLOCK_MONOTONIC*/, (long)ts, 0, 0, 0, 0) < 0)
		return 0;
	return ts[0] * 1000000000L + ts[1];
}

static const char REGS[] = "/sys/bus/i2c/drivers/syv690/6-006a/registers";
static const char VENDOR[] = "/sys/bus/usb/devices/1-1/idVendor";
static const char LOG[] = "/data/local/tmp/otgkeep.log";

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* находит "Reg[XX] = 0xNN" и возвращает значение, или -1 */
static int reg_val(const char *buf, long len, const char *key)
{
	for (long i = 0; i + 12 < len; i++) {
		int ok = 1;
		for (int k = 0; k < 12; k++)
			if (buf[i + k] != key[k]) { ok = 0; break; }
		if (!ok) continue;
		int h = hexval(buf[i + 12]), l = hexval(buf[i + 13]);
		if (h < 0 || l < 0) return -1;
		return (h << 4) | l;
	}
	return -1;
}

static int glasses_present(void)
{
	char b[16];
	int fd = (int)sys(SYS_openat, AT_FDCWD, (long)VENDOR, O_RDONLY, 0, 0, 0);
	if (fd < 0) return 0;
	long n = sys(SYS_read, fd, (long)b, sizeof(b), 0, 0, 0);
	sys(SYS_close, fd, 0, 0, 0, 0, 0);
	if (n < 4) return 0;
	return b[0] == '3' && b[1] == '3' && b[2] == '1' && b[3] == '8';
}

static void sleep_ms(long ms)
{
	long ts[2];
	ts[0] = ms / 1000;
	ts[1] = (ms % 1000) * 1000000L;
	sys(SYS_nanosleep, (long)ts, 0, 0, 0, 0, 0);
}

static void logfix(int reg, long gap_us)
{
	char out[96]; long p = 0;
	char head[] = "fix reg=0x";
	bcopy(head, out, sizeof(head) - 1); p = sizeof(head) - 1;
	utoa((u64)reg, out, &p);
	out[p++] = ' '; out[p++] = 'g'; out[p++] = 'a'; out[p++] = 'p'; out[p++] = '=';
	utoa((u64)gap_us, out, &p);
	out[p++] = 'u'; out[p++] = 's'; out[p++] = '\n';
	int fd = (int)sys(SYS_openat, AT_FDCWD, (long)LOG, O_WRONLY | O_APPEND | O_CREAT, 0644, 0, 0);
	if (fd >= 0) { sys(SYS_write, fd, (long)out, p, 0, 0, 0); sys(SYS_close, fd, 0, 0, 0, 0, 0); }
}

void _start(void)
{
	char buf[1024];
	/* обнулить лог */
	int lf = (int)sys(SYS_openat, AT_FDCWD, (long)LOG, O_WRONLY | O_TRUNC | O_CREAT, 0644, 0, 0);
	if (lf >= 0) sys(SYS_close, lf, 0, 0, 0, 0, 0);

	long last_ok = now_ns();
	u64 iters = 0;
	int was_off = 0;

	for (;;) {
		if (!glasses_present()) { sleep_ms(300); continue; }

		int fd = (int)sys(SYS_openat, AT_FDCWD, (long)REGS, O_RDONLY, 0, 0, 0);
		if (fd < 0) { sleep_ms(20); continue; }
		long n = sys(SYS_read, fd, (long)buf, sizeof(buf) - 1, 0, 0, 0);
		sys(SYS_close, fd, 0, 0, 0, 0, 0);
		if (n <= 0) { sleep_ms(5); continue; }
		buf[n] = 0;
		iters++;

		int v03 = reg_val(buf, n, "Reg[03] = 0x");
		int v0a = reg_val(buf, n, "Reg[0a] = 0x");
		long t = now_ns();

		if (v03 >= 0 && !(v03 & 0x20)) {
			int w = (int)sys(SYS_openat, AT_FDCWD, (long)REGS, O_WRONLY, 0, 0, 0);
			if (w >= 0) {
				char cmd[] = "03 2a\n";
				sys(SYS_write, w, (long)cmd, sizeof(cmd) - 1, 0, 0, 0);
				sys(SYS_close, w, 0, 0, 0, 0, 0);
			}
			logfix(v03, (t - last_ok) / 1000);
			was_off = 1;
		} else if (v03 >= 0) {
			last_ok = t;
			was_off = 0;
		}
		if (v0a >= 0 && v0a != 0xb6) {
			int w = (int)sys(SYS_openat, AT_FDCWD, (long)REGS, O_WRONLY, 0, 0, 0);
			if (w >= 0) {
				char cmd[] = "0a b6\n";
				sys(SYS_write, w, (long)cmd, sizeof(cmd) - 1, 0, 0, 0);
				sys(SYS_close, w, 0, 0, 0, 0, 0);
			}
		}
		if (!(iters & 0x1fff)) {
			/* отметка о живости: пишем раз в 8192 итерации */
			char out[48]; long p = 0;
			char head[] = "alive iters=";
			bcopy(head, out, sizeof(head) - 1); p = sizeof(head) - 1;
			utoa(iters, out, &p);
			out[p++] = ' '; out[p++] = 'o'; out[p++] = 'f'; out[p++] = 'f'; out[p++] = '=';
			out[p++] = was_off ? '1' : '0'; out[p++] = '\n';
			int f = (int)sys(SYS_openat, AT_FDCWD, (long)LOG, O_WRONLY | O_APPEND | O_CREAT, 0644, 0, 0);
			if (f >= 0) { sys(SYS_write, f, (long)out, p, 0, 0, 0); sys(SYS_close, f, 0, 0, 0, 0, 0); }
		}
	}
}
