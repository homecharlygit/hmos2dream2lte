/*
 * hmos-gpt: carve the HarmonyOS partitions out of the end of USERDATA on a GPT disk.
 *
 *   hmos-gpt <disk> show
 *   hmos-gpt <disk> check  <LAST>:<START> NAME:MiB [NAME:MiB ...]
 *   hmos-gpt <disk> apply  <LAST>:<START> NAME:MiB [NAME:MiB ...]
 *   hmos-gpt <disk> backup <file>          (primary header+entries and backup entries+header)
 *   hmos-gpt <disk> restore <file>
 *
 * apply: the last partition by position must be named <LAST> and start at sector <START> (the layout this
 * was written for, anything else is refused). It is shrunk so that the new partitions, 1 MiB aligned, fit
 * after it up to the last usable sector; they get the type GUID of the partition named SYSTEM (or of <LAST>)
 * and random unique GUIDs. Both the primary and the backup GPT are rewritten with fresh CRCs. Nothing else
 * changes: the start of <LAST> and every other partition stay where they are. Running it again when the new
 * partitions already exist with these sizes does nothing.
 *
 * Built static for aarch64 (TWRP has no sgdisk) and for the host (tests on a disk image).
 * License: GPL-2.0
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_NEW 16

struct gpt_header {
	char sig[8];
	uint32_t rev, hsize, hcrc, rsv;
	uint64_t cur, bak, first, last;
	uint8_t guid[16];
	uint64_t ent_lba;
	uint32_t nent, esize, ecrc;
} __attribute__((packed));

struct gpt_entry {
	uint8_t type[16], uniq[16];
	uint64_t start, end, attr;
	uint16_t name[36];
} __attribute__((packed));

static int fd = -1;
static uint8_t *hdr_blk;	/* the primary header sector as read: keeps bytes past the 92 we know */
static uint32_t lbs;
static uint64_t nsec;

static uint32_t crc32(const void *buf, size_t len)
{
	static uint32_t t[256];
	if (!t[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
			t[i] = c;
		}
	uint32_t c = 0xffffffffu;
	const uint8_t *p = buf;
	while (len--)
		c = t[(c ^ *p++) & 0xff] ^ (c >> 8);
	return c ^ 0xffffffffu;
}

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "hmos-gpt: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static void rd(uint64_t lba, void *buf, size_t len)
{
	if (pread(fd, buf, len, (off_t)(lba * lbs)) != (ssize_t)len)
		die("read at sector %" PRIu64 ": %s", lba, strerror(errno));
}

static void wr(uint64_t lba, const void *buf, size_t len)
{
	if (pwrite(fd, buf, len, (off_t)(lba * lbs)) != (ssize_t)len)
		die("write at sector %" PRIu64 ": %s", lba, strerror(errno));
}

static void name_get(const struct gpt_entry *e, char *out)
{
	int i;
	for (i = 0; i < 36 && e->name[i]; i++)
		out[i] = e->name[i] < 128 ? (char)e->name[i] : '?';
	out[i] = 0;
}

static void name_set(struct gpt_entry *e, const char *s)
{
	memset(e->name, 0, sizeof(e->name));
	for (int i = 0; i < 36 && s[i]; i++)
		e->name[i] = (uint8_t)s[i];
}

static int empty(const struct gpt_entry *e)
{
	static const uint8_t z[16];
	return !memcmp(e->type, z, 16);
}

/* reads and checks the primary GPT; returns the entries array (nent * esize bytes) */
static uint8_t *load(struct gpt_header *h, size_t *elen)
{
	uint8_t *blk = malloc(lbs);
	rd(1, blk, lbs);
	memcpy(h, blk, sizeof(*h));
	if (memcmp(h->sig, "EFI PART", 8))
		die("no GPT on this disk");
	if (h->hsize < 92 || h->hsize > lbs)
		die("bad GPT header size %u", h->hsize);
	uint32_t want = h->hcrc;
	((struct gpt_header *)blk)->hcrc = 0;
	if (crc32(blk, h->hsize) != want)
		die("primary GPT header CRC mismatch");
	hdr_blk = blk;
	if (h->esize != sizeof(struct gpt_entry))
		die("entry size %u not supported", h->esize);
	if (h->bak != nsec - 1)
		die("backup header at %" PRIu64 ", disk ends at %" PRIu64, h->bak, nsec - 1);
	*elen = (size_t)h->nent * h->esize;
	size_t rlen = (*elen + lbs - 1) / lbs * lbs;
	uint8_t *ent = calloc(1, rlen);
	rd(h->ent_lba, ent, rlen);
	if (crc32(ent, *elen) != h->ecrc)
		die("primary GPT entries CRC mismatch");
	return ent;
}

/* header sector: the known fields over the original sector, CRC over hsize bytes (Samsung uses 512) */
static void put_header(uint64_t lba, const struct gpt_header *h)
{
	uint8_t *blk = malloc(lbs);
	memcpy(blk, hdr_blk, lbs);
	memcpy(blk, h, sizeof(*h));
	struct gpt_header *b = (struct gpt_header *)blk;
	b->hcrc = 0;
	b->hcrc = crc32(blk, h->hsize);
	wr(lba, blk, lbs);
	free(blk);
}

static void store(struct gpt_header *h, uint8_t *ent, size_t elen)
{
	size_t rlen = (elen + lbs - 1) / lbs * lbs;
	uint64_t bent = nsec - 1 - rlen / lbs;	/* backup entries just before the backup header */

	h->ecrc = crc32(ent, elen);
	/* backup first: a power cut then leaves a valid primary */
	struct gpt_header b = *h;
	b.cur = nsec - 1;
	b.bak = 1;
	b.ent_lba = bent;
	wr(bent, ent, rlen);
	put_header(nsec - 1, &b);
	fsync(fd);

	wr(h->ent_lba, ent, rlen);
	put_header(1, h);
	fsync(fd);
}

static void show(struct gpt_header *h, uint8_t *ent)
{
	printf("sector %u bytes, %" PRIu64 " sectors, usable %" PRIu64 "-%" PRIu64 "\n", lbs, nsec, h->first,
	       h->last);
	for (uint32_t i = 0; i < h->nent; i++) {
		struct gpt_entry *e = (struct gpt_entry *)(ent + (size_t)i * h->esize);
		if (empty(e))
			continue;
		char n[37];
		name_get(e, n);
		printf("%3u %-16s %10" PRIu64 " %10" PRIu64 " %10.1f MiB\n", i + 1, n, e->start, e->end,
		       (double)(e->end - e->start + 1) * lbs / 1048576.0);
	}
}

static void rnd(uint8_t *g)
{
	int r = open("/dev/urandom", O_RDONLY);
	if (r < 0 || read(r, g, 16) != 16)
		die("no /dev/urandom");
	close(r);
	g[7] = (g[7] & 0x0f) | 0x40;	/* version 4 (mixed-endian field) */
	g[8] = (g[8] & 0x3f) | 0x80;
}

int main(int argc, char **argv)
{
	if (argc < 3)
		die("usage: hmos-gpt <disk> show|check|apply|backup|restore ...");
	const char *disk = argv[1], *cmd = argv[2];
	int write_mode = !strcmp(cmd, "apply") || !strcmp(cmd, "restore");
	fd = open(disk, (write_mode ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	if (fd < 0)
		die("%s: %s", disk, strerror(errno));
	struct stat st;
	fstat(fd, &st);
	if (S_ISBLK(st.st_mode)) {
		uint64_t bytes;
		int ss;
		if (ioctl(fd, BLKSSZGET, &ss) || ioctl(fd, BLKGETSIZE64, &bytes))
			die("%s: block size: %s", disk, strerror(errno));
		lbs = (uint32_t)ss;
		nsec = bytes / lbs;
	} else {
		lbs = getenv("HMOS_GPT_LBS") ? (uint32_t)atoi(getenv("HMOS_GPT_LBS")) : 4096;
		nsec = (uint64_t)st.st_size / lbs;
	}

	if (!strcmp(cmd, "restore")) {
		if (argc != 4)
			die("restore <file>");
		FILE *f = fopen(argv[3], "rb");
		if (!f)
			die("%s: %s", argv[3], strerror(errno));
		uint64_t magic, n1, n2, l;
		if (fread(&magic, 8, 1, f) != 1 || magic != 0x31545047534f4d48ull || fread(&l, 8, 1, f) != 1 ||
		    fread(&n1, 8, 1, f) != 1 || fread(&n2, 8, 1, f) != 1)
			die("%s: not an hmos-gpt backup", argv[3]);
		if (l != lbs || n2 + n1 > nsec)
			die("%s: made for another disk", argv[3]);
		uint8_t *a = malloc(n1 * lbs), *b = malloc(n2 * lbs);
		if (fread(a, lbs, n1, f) != n1 || fread(b, lbs, n2, f) != n2)
			die("%s: truncated", argv[3]);
		fclose(f);
		if (memcmp(a + lbs, "EFI PART", 8))
			die("%s: no GPT inside", argv[3]);
		if (!memcmp(b + (n2 - 1) * lbs, "EFI PART", 8))
			wr(nsec - n2, b, n2 * lbs);
		else	/* there was no backup GPT: clear the one apply wrote */
			wr(nsec - 1, memset(b, 0, lbs), lbs);
		wr(0, a, n1 * lbs);
		fsync(fd);
		ioctl(fd, BLKRRPART);
		printf("GPT restored from %s\n", argv[3]);
		return 0;
	}

	struct gpt_header h;
	size_t elen;
	uint8_t *ent = load(&h, &elen);
	size_t rlen = (elen + lbs - 1) / lbs * lbs;

	if (!strcmp(cmd, "show")) {
		show(&h, ent);
		return 0;
	}
	if (!strcmp(cmd, "backup")) {
		if (argc != 4)
			die("backup <file>");
		uint64_t n1 = h.ent_lba + rlen / lbs, n2 = rlen / lbs + 1;
		uint8_t *a = malloc(n1 * lbs), *b = malloc(n2 * lbs);
		rd(0, a, n1 * lbs);
		rd(nsec - n2, b, n2 * lbs);
		FILE *f = fopen(argv[3], "wb");
		uint64_t magic = 0x31545047534f4d48ull, l = lbs;	/* "HMOSGPT1" */
		if (!f || fwrite(&magic, 8, 1, f) != 1 || fwrite(&l, 8, 1, f) != 1 || fwrite(&n1, 8, 1, f) != 1 ||
		    fwrite(&n2, 8, 1, f) != 1 || fwrite(a, lbs, n1, f) != n1 || fwrite(b, lbs, n2, f) != n2 ||
		    fclose(f))
			die("%s: %s", argv[3], strerror(errno));
		printf("GPT saved to %s\n", argv[3]);
		return 0;
	}
	if (strcmp(cmd, "check") && strcmp(cmd, "apply"))
		die("unknown command %s", cmd);
	if (argc < 5 || argc - 4 > MAX_NEW)
		die("%s <LAST>:<START> NAME:MiB ...", cmd);

	char last_name[37];
	uint64_t last_start;
	if (sscanf(argv[3], "%36[^:]:%" SCNu64, last_name, &last_start) != 2)
		die("bad <LAST>:<START> %s", argv[3]);

	struct { char name[37]; uint64_t sectors; } nw[MAX_NEW];
	int nn = argc - 4;
	uint64_t total = 0, align = 1048576 / lbs;
	for (int i = 0; i < nn; i++) {
		unsigned mib;
		if (sscanf(argv[4 + i], "%36[^:]:%u", nw[i].name, &mib) != 2 || !mib)
			die("bad NAME:MiB %s", argv[4 + i]);
		nw[i].sectors = (uint64_t)mib * align;
		total += nw[i].sectors;
	}

	/* find the last partition by position, a type to reuse, free slots, and new names already present */
	struct gpt_entry *lastp = NULL, *sys = NULL;
	int present = 0, free_slots = 0;
	for (uint32_t i = 0; i < h.nent; i++) {
		struct gpt_entry *e = (struct gpt_entry *)(ent + (size_t)i * h.esize);
		if (empty(e)) {
			free_slots++;
			continue;
		}
		char n[37];
		name_get(e, n);
		if (!strcmp(n, "SYSTEM"))
			sys = e;
		for (int k = 0; k < nn; k++)
			if (!strcmp(n, nw[k].name) && e->end - e->start + 1 == nw[k].sectors)
				present++;
		if (!lastp || e->start > lastp->start)
			lastp = e;
	}
	if (present == nn) {
		printf("already partitioned: %d HarmonyOS partitions present\n", nn);
		return 0;
	}
	if (present)
		die("some of the partitions exist already with other sizes: restore the backup first");

	char ln[37];
	name_get(lastp, ln);
	if (strcmp(ln, last_name) || lastp->start != last_start)
		die("unexpected layout: the last partition is %s at %" PRIu64 ", expected %s at %" PRIu64, ln,
		    lastp->start, last_name, last_start);
	if (free_slots < nn)
		die("only %d free GPT entries, need %d", free_slots, nn);

	uint64_t first_new = (h.last + 1 - total) / align * align;
	if (first_new <= lastp->start + 1024 * align)
		die("USERDATA would get smaller than 4 GiB");
	uint64_t old_end = lastp->end;
	printf("%s: %" PRIu64 "-%" PRIu64 " (%.1f MiB) -> %" PRIu64 "-%" PRIu64 " (%.1f MiB)\n", ln, lastp->start,
	       old_end, (double)(old_end - lastp->start + 1) * lbs / 1048576.0, lastp->start, first_new - 1,
	       (double)(first_new - lastp->start) * lbs / 1048576.0);
	lastp->end = first_new - 1;

	uint64_t at = first_new;
	for (int k = 0; k < nn; k++) {
		struct gpt_entry *e = NULL;
		for (uint32_t i = 0; i < h.nent && !e; i++) {
			struct gpt_entry *c = (struct gpt_entry *)(ent + (size_t)i * h.esize);
			if (empty(c))
				e = c;
		}
		memset(e, 0, sizeof(*e));
		memcpy(e->type, (sys ? sys : lastp)->type, 16);
		rnd(e->uniq);
		e->start = at;
		e->end = at + nw[k].sectors - 1;
		if (e->end > h.last)
			e->end = h.last;	/* the last one takes what alignment left */
		name_set(e, nw[k].name);
		printf("new %-16s %10" PRIu64 " %10" PRIu64 " %10.1f MiB\n", nw[k].name, e->start, e->end,
		       (double)(e->end - e->start + 1) * lbs / 1048576.0);
		at = e->end + 1;
	}

	if (!strcmp(cmd, "check")) {
		printf("check only: nothing written\n");
		return 0;
	}
	store(&h, ent, elen);
	printf("GPT written\n");
	if (S_ISBLK(st.st_mode)) {
		if (ioctl(fd, BLKRRPART))
			printf("partition table not re-read (%s): reboot to recovery before using the new partitions\n",
			       strerror(errno));
		else
			printf("partition table re-read\n");
	}
	return 0;
}
