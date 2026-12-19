/*
 * Freestanding init for the QEMU boot smoke test.
 *
 * Built with `clang --target=aarch64-linux-gnu -nostdlib -static`, so it has
 * no libc: raw aarch64 syscalls only. It mounts the pseudo filesystems,
 * loads every module in /mods in name order, prints one machine-readable
 * `RESULT <name> rc=<n>` line per module, then powers the machine off.
 *
 * The CI job greps the console log for those lines; a missing
 * `QEMU_SMOKE_DONE` marker means the kernel died before the last module.
 */

typedef unsigned long u64;
typedef long s64;

#define SYS_MOUNT 40
#define SYS_OPENAT 56
#define SYS_CLOSE 57
#define SYS_GETDENTS64 61
#define SYS_LSEEK 62
#define SYS_READ 63
#define SYS_WRITE 64
#define SYS_NANOSLEEP 101
#define SYS_INIT_MODULE 105
#define SYS_REBOOT 142

#define AT_FDCWD (-100)
#define O_RDONLY 0
#define SEEK_SET 0
#define SEEK_END 2
#define MAX_MODULES 32
#define NAME_MAX 160
#define MODBUF_SIZE (4UL * 1024 * 1024)

static unsigned char modbuf[MODBUF_SIZE];

/* The compiler may emit calls to these even in freestanding code. */
void *memset(void *d, int c, unsigned long n)
{
	unsigned char *p = d;

	while (n--)
		*p++ = (unsigned char)c;
	return d;
}

void *memcpy(void *d, const void *s, unsigned long n)
{
	unsigned char *dp = d;
	const unsigned char *sp = s;

	while (n--)
		*dp++ = *sp++;
	return d;
}

static long sc5(long n, long a, long b, long c, long d, long e)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	__asm__ volatile("svc #0"
			 : "+r"(x0)
			 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
			 : "memory");
	return x0;
}

static unsigned long slen(const char *s)
{
	unsigned long n = 0;

	while (s[n])
		n++;
	return n;
}

static void puts_(const char *s)
{
	sc5(SYS_WRITE, 1, (long)s, (long)slen(s), 0, 0);
}

static void putn(long v)
{
	char b[24];
	int i = (int)sizeof(b);

	if (v < 0) {
		puts_("-");
		v = -v;
	}
	do {
		b[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	sc5(SYS_WRITE, 1, (long)&b[i], (long)((int)sizeof(b) - i), 0, 0);
}

static int sgn(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a - *b;
}

struct dirent64 {
	u64 ino;
	s64 off;
	unsigned short reclen;
	unsigned char type;
	char name[];
};

static int list_mods(char names[MAX_MODULES][NAME_MAX])
{
	char dbuf[4096];
	long fd, n, off;
	int count = 0;

	fd = sc5(SYS_OPENAT, AT_FDCWD, (long)"/mods", O_RDONLY, 0, 0);
	if (fd < 0)
		return -1;
	while ((n = sc5(SYS_GETDENTS64, fd, (long)dbuf, (long)sizeof(dbuf), 0, 0)) > 0) {
		for (off = 0; off < n;) {
			struct dirent64 *d = (struct dirent64 *)(dbuf + off);
			int i = 0;

			off += d->reclen;
			if (d->name[0] == '.' || count >= MAX_MODULES)
				continue;
			while (d->name[i] && i < NAME_MAX - 1) {
				names[count][i] = d->name[i];
				i++;
			}
			names[count][i] = 0;
			count++;
		}
	}
	sc5(SYS_CLOSE, fd, 0, 0, 0, 0);
	return count;
}

static void sort_names(char names[MAX_MODULES][NAME_MAX], int count)
{
	int i, j;
	char tmp[NAME_MAX];

	for (i = 1; i < count; i++) {
		for (j = i; j > 0 && sgn(names[j - 1], names[j]) > 0; j--) {
			int k = 0;

			while (k < NAME_MAX && (tmp[k] = names[j - 1][k]))
				k++;
			k = 0;
			while (k < NAME_MAX && (names[j - 1][k] = names[j][k]))
				k++;
			k = 0;
			while (k < NAME_MAX && (names[j][k] = tmp[k]))
				k++;
		}
	}
}

static void join(char *dst, const char *a, const char *b)
{
	int i = 0, j = 0;

	while (a[i]) {
		dst[i] = a[i];
		i++;
	}
	while (b[j]) {
		dst[i + j] = b[j];
		j++;
	}
	dst[i + j] = 0;
}

static long load_one(const char *name)
{
	char path[NAME_MAX + 8];
	const char *params = "";
	long fd, size, got = 0, rc;
	int i = 0;

	/*
	 * "name.ko:param=value,param2" - the whole string is the file name,
	 * the tail after the colon is handed to init_module.
	 */
	while (name[i] && name[i] != ':' && i < NAME_MAX - 1)
		i++;
	if (name[i] == ':')
		params = name + i + 1;

	join(path, "/mods/", name);
	fd = sc5(SYS_OPENAT, AT_FDCWD, (long)path, O_RDONLY, 0, 0);
	if (fd < 0)
		return fd;
	size = sc5(SYS_LSEEK, fd, 0, SEEK_END, 0, 0);
	sc5(SYS_LSEEK, fd, 0, SEEK_SET, 0, 0);
	if (size <= 0 || (u64)size > MODBUF_SIZE) {
		sc5(SYS_CLOSE, fd, 0, 0, 0, 0);
		return -27; /* -EFBIG */
	}
	while (got < size) {
		long r = sc5(SYS_READ, fd, (long)(modbuf + got), size - got, 0, 0);

		if (r <= 0)
			break;
		got += r;
	}
	sc5(SYS_CLOSE, fd, 0, 0, 0, 0);
	if (got != size)
		return -5; /* -EIO */
	rc = sc5(SYS_INIT_MODULE, (long)modbuf, got, (long)params, 0, 0);
	return rc;
}

void _start(void)
{
	char names[MAX_MODULES][NAME_MAX];
	static const long ts[2] = { 1, 0 };
	int count, i;

	sc5(SYS_MOUNT, (long)"proc", (long)"/proc", (long)"proc", 0, 0);
	sc5(SYS_MOUNT, (long)"sysfs", (long)"/sys", (long)"sysfs", 0, 0);
	sc5(SYS_MOUNT, (long)"devtmpfs", (long)"/dev", (long)"devtmpfs", 0, 0);

	puts_("QEMU_INIT start\n");
	count = list_mods(names);
	if (count <= 0) {
		puts_("QEMU_INIT no modules found\n");
	} else {
		sort_names(names, count);
		for (i = 0; i < count; i++) {
			long rc = load_one(names[i]);

			/*
			 * 以换行开头：模块 init 的内核日志可能正好落在上一行末尾，
			 * 否则 RESULT 行会被它整段插进来。
			 * Start on a fresh line: a module's kernel log can land at the
			 * end of the previous line and split the RESULT line otherwise.
			 */
			puts_("\nRESULT ");
			puts_(names[i]);
			puts_(" rc=");
			putn(rc);
			puts_(rc == 0 ? " ok\n" : " fail\n");
		}
	}
	puts_("QEMU_SMOKE_DONE\n");

	sc5(SYS_REBOOT, 0xfee1dead, 672274793, 0x4321fedc, 0, 0);
	for (;;)
		sc5(SYS_NANOSLEEP, (long)ts, 0, 0, 0, 0);
}
