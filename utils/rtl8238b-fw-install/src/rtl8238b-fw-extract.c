// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extract the Realtek RTL8238B PSE firmware from a Ubiquiti UniFi Switch
 * Flex (USF5P) firmware image.
 *
 * Image layout (as of 7.6.11):
 *   UBNT header -> "PART" sections -> "kernel0" FIT image
 *     -> /images/<kernel>/data: LZMA (alone) compressed kernel
 *       -> embedded initramfs: LZMA (alone) compressed newc cpio
 *         -> lib/firmware/pse_fw (symlink to the actual firmware file)
 *
 * usage: rtl8238b-fw-extract [-n name] <ubiquiti-image> <output>
 */

#include <errno.h>
#include <lzma.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FDT_MAGIC	0xd00dfeed
#define FDT_BEGIN_NODE	1
#define FDT_END_NODE	2
#define FDT_PROP	3
#define FDT_NOP		4
#define FDT_END		9

#define CPIO_HDR_LEN	110
#define CPIO_MODE_FMT	0170000
#define CPIO_MODE_REG	0100000
#define CPIO_MODE_LNK	0120000

#define FW_DIR		"lib/firmware/"
#define MAX_KERNEL_SIZE	(64u << 20)
#define MAX_INITRD_SIZE	(64u << 20)

struct buf {
	uint8_t *data;
	size_t len;
};

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[1] << 8 | p[0];
}

static int read_file(const char *path, struct buf *b)
{
	FILE *f = fopen(path, "rb");
	long len;

	if (!f)
		return -errno;

	if (fseek(f, 0, SEEK_END) || (len = ftell(f)) < 0 ||
	    fseek(f, 0, SEEK_SET)) {
		fclose(f);
		return -EIO;
	}

	b->data = malloc(len ? len : 1);
	if (!b->data) {
		fclose(f);
		return -ENOMEM;
	}

	b->len = fread(b->data, 1, len, f);
	fclose(f);

	return b->len == (size_t)len ? 0 : -EIO;
}

/*
 * Find the LZMA compressed kernel inside a FIT image starting at @fit.
 * Returns 0 and fills @data/@len on success.
 */
static int fit_find_kernel(const uint8_t *fit, size_t avail,
			   const uint8_t **data, size_t *len)
{
	uint32_t totalsize, off_struct, off_strings, size_strings;
	const uint8_t *p, *end, *strings;
	const uint8_t *cur_data = NULL;
	size_t cur_len = 0;
	bool is_kernel = false, is_lzma = false;
	int depth = 0, image_depth = -1;

	if (avail < 40 || be32(fit) != FDT_MAGIC)
		return -EINVAL;

	totalsize = be32(fit + 4);
	off_struct = be32(fit + 8);
	off_strings = be32(fit + 12);
	size_strings = be32(fit + 32);

	if (totalsize > avail || off_struct >= totalsize ||
	    off_strings + size_strings > totalsize)
		return -EINVAL;

	strings = fit + off_strings;
	p = fit + off_struct;
	end = fit + totalsize;

	while (p + 4 <= end) {
		uint32_t tok = be32(p);

		p += 4;

		switch (tok) {
		case FDT_BEGIN_NODE: {
			const uint8_t *name = p;
			size_t nlen = strnlen((const char *)name, end - p);

			p += (nlen + 1 + 3) & ~3u;
			depth++;

			/* /images/<image> nodes sit at depth 3 */
			if (depth == 2 && !strcmp((const char *)name, "images"))
				image_depth = 3;

			if (depth == image_depth) {
				cur_data = NULL;
				cur_len = 0;
				is_kernel = is_lzma = false;
			}
			break;
		}
		case FDT_END_NODE:
			if (depth == image_depth && is_kernel && is_lzma &&
			    cur_data) {
				*data = cur_data;
				*len = cur_len;
				return 0;
			}
			if (depth == 2)
				image_depth = -1;
			depth--;
			break;
		case FDT_PROP: {
			uint32_t plen, nameoff;
			const char *pname;

			if (p + 8 > end)
				return -EINVAL;

			plen = be32(p);
			nameoff = be32(p + 4);
			p += 8;

			if (nameoff >= size_strings || plen > (size_t)(end - p))
				return -EINVAL;

			pname = (const char *)strings + nameoff;

			if (depth == image_depth) {
				if (!strcmp(pname, "data")) {
					cur_data = p;
					cur_len = plen;
				} else if (!strcmp(pname, "type")) {
					is_kernel = !strncmp((const char *)p,
							     "kernel", plen);
				} else if (!strcmp(pname, "compression")) {
					is_lzma = !strncmp((const char *)p,
							   "lzma", plen);
				}
			}

			p += (plen + 3) & ~3u;
			break;
		}
		case FDT_NOP:
			break;
		case FDT_END:
			return -ENOENT;
		default:
			return -EINVAL;
		}
	}

	return -ENOENT;
}

/*
 * Decompress an LZMA (alone) stream. Trailing data after the end of the
 * stream is ignored. When @peek is non-zero, stop after @peek output bytes.
 */
static int lzma_unpack(const uint8_t *in, size_t in_len, size_t max_out,
		       size_t peek, struct buf *out)
{
	lzma_stream strm = LZMA_STREAM_INIT;
	size_t cap = peek ? peek : 1u << 20;
	lzma_ret ret;

	out->len = 0;
	out->data = malloc(cap);
	if (!out->data)
		return -ENOMEM;

	if (lzma_alone_decoder(&strm, UINT64_MAX) != LZMA_OK) {
		free(out->data);
		out->data = NULL;
		return -EINVAL;
	}

	strm.next_in = in;
	strm.avail_in = in_len;

	for (;;) {
		if (out->len == cap) {
			uint8_t *n;

			if (peek)
				break;
			if (cap >= max_out) {
				ret = LZMA_MEMLIMIT_ERROR;
				break;
			}
			cap *= 2;
			n = realloc(out->data, cap);
			if (!n) {
				ret = LZMA_MEM_ERROR;
				break;
			}
			out->data = n;
		}

		strm.next_out = out->data + out->len;
		strm.avail_out = cap - out->len;

		ret = lzma_code(&strm, LZMA_FINISH);
		out->len = cap - strm.avail_out;

		if (ret != LZMA_OK)
			break;
	}

	lzma_end(&strm);

	if (peek ? out->len == peek : ret == LZMA_STREAM_END)
		return 0;

	free(out->data);
	out->data = NULL;
	out->len = 0;
	return -EINVAL;
}

/* An LZMA alone header with unknown size, as used for the initramfs. */
static bool lzma_header_plausible(const uint8_t *p)
{
	uint32_t dict = le32(p + 1);
	int i;

	if (p[0] >= 9 * 5 * 5)
		return false;

	if (dict < 4096 || dict > (1u << 26) || (dict & (dict - 1)))
		return false;

	for (i = 5; i < 13; i++)
		if (p[i] != 0xff)
			return false;

	return true;
}

static int find_initramfs(const struct buf *kernel, struct buf *cpio)
{
	size_t i;

	for (i = 0; i + 13 < kernel->len; i++) {
		struct buf peek;

		if (!lzma_header_plausible(kernel->data + i))
			continue;

		if (lzma_unpack(kernel->data + i, kernel->len - i, 0, 6, &peek))
			continue;

		if (memcmp(peek.data, "070701", 6)) {
			free(peek.data);
			continue;
		}
		free(peek.data);

		return lzma_unpack(kernel->data + i, kernel->len - i,
				   MAX_INITRD_SIZE, 0, cpio);
	}

	return -ENOENT;
}

static int hex_field(const uint8_t *p, uint32_t *val)
{
	char tmp[9];
	char *end;

	memcpy(tmp, p, 8);
	tmp[8] = '\0';
	*val = strtoul(tmp, &end, 16);

	return *end ? -EINVAL : 0;
}

static const char *cpio_norm(const char *name)
{
	while (*name == '/' || (name[0] == '.' && name[1] == '/'))
		name += (*name == '/') ? 1 : 2;

	return name;
}

/* Find @path in a newc cpio archive. */
static int cpio_find(const struct buf *cpio, const char *path, uint32_t *mode,
		     const uint8_t **data, uint32_t *len)
{
	size_t off = 0;

	while (off + CPIO_HDR_LEN <= cpio->len) {
		const uint8_t *h = cpio->data + off;
		uint32_t fmode, fsize, nsize;
		const char *name;

		if (memcmp(h, "070701", 6) && memcmp(h, "070702", 6))
			return -EINVAL;

		if (hex_field(h + 14, &fmode) || hex_field(h + 54, &fsize) ||
		    hex_field(h + 94, &nsize))
			return -EINVAL;

		if (!nsize || off + CPIO_HDR_LEN + nsize > cpio->len)
			return -EINVAL;

		name = (const char *)h + CPIO_HDR_LEN;
		if (name[nsize - 1] != '\0')
			return -EINVAL;

		if (!strcmp(name, "TRAILER!!!"))
			return -ENOENT;

		off = (off + CPIO_HDR_LEN + nsize + 3) & ~(size_t)3;
		if (off + fsize > cpio->len)
			return -EINVAL;

		if (!strcmp(cpio_norm(name), path)) {
			*mode = fmode;
			*data = cpio->data + off;
			*len = fsize;
			return 0;
		}

		off = (off + fsize + 3) & ~(size_t)3;
	}

	return -ENOENT;
}

static int extract_firmware(const struct buf *cpio, const char *name,
			    const uint8_t **data, uint32_t *len)
{
	char target[256], path[sizeof(FW_DIR) + sizeof(target)];
	int i, ret;

	snprintf(path, sizeof(path), FW_DIR "%s", name);

	/* follow up to a few levels of symlinks inside lib/firmware */
	for (i = 0; i < 4; i++) {
		uint32_t mode;

		ret = cpio_find(cpio, path, &mode, data, len);
		if (ret)
			return ret;

		if ((mode & CPIO_MODE_FMT) == CPIO_MODE_REG) {
			fprintf(stderr, "found %s (%u bytes)\n", path, *len);
			return 0;
		}

		if ((mode & CPIO_MODE_FMT) != CPIO_MODE_LNK ||
		    *len >= sizeof(target))
			return -EINVAL;

		memcpy(target, *data, *len);
		target[*len] = '\0';

		if (target[0] == '/')
			snprintf(path, sizeof(path), "%s",
				 cpio_norm(target));
		else
			snprintf(path, sizeof(path), FW_DIR "%s", target);
	}

	return -ELOOP;
}

static int write_file(const char *path, const uint8_t *data, size_t len)
{
	FILE *f = fopen(path, "wb");
	int ret = 0;

	if (!f)
		return -errno;

	if (fwrite(data, 1, len, f) != len)
		ret = -EIO;

	if (fclose(f) && !ret)
		ret = -errno;

	return ret;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-n name] <ubiquiti-image> <output>\n"
		"  -n name   firmware file in lib/firmware (default: pse_fw)\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *name = "pse_fw";
	struct buf image = { 0 }, kernel = { 0 }, cpio = { 0 };
	const uint8_t *kdata = NULL, *fw;
	size_t klen = 0, i;
	uint32_t fw_len;
	int opt, ret;

	while ((opt = getopt(argc, argv, "n:h")) != -1) {
		switch (opt) {
		case 'n':
			name = optarg;
			break;
		default:
			usage(argv[0]);
			return 2;
		}
	}

	if (argc - optind != 2) {
		usage(argv[0]);
		return 2;
	}

	ret = read_file(argv[optind], &image);
	if (ret) {
		fprintf(stderr, "cannot read %s: %s\n", argv[optind],
			strerror(-ret));
		return 1;
	}

	if (image.len < 4 || memcmp(image.data, "UBNT", 4)) {
		fprintf(stderr, "%s is not a Ubiquiti firmware image\n",
			argv[optind]);
		return 1;
	}

	for (i = 0; i + 4 <= image.len; i += 4) {
		if (be32(image.data + i) != FDT_MAGIC)
			continue;
		if (!fit_find_kernel(image.data + i, image.len - i, &kdata,
				     &klen))
			break;
	}
	if (!kdata) {
		fprintf(stderr, "no LZMA kernel found in FIT image\n");
		return 1;
	}

	ret = lzma_unpack(kdata, klen, MAX_KERNEL_SIZE, 0, &kernel);
	free(image.data);
	if (ret) {
		fprintf(stderr, "failed to decompress kernel\n");
		return 1;
	}

	ret = find_initramfs(&kernel, &cpio);
	free(kernel.data);
	if (ret) {
		fprintf(stderr, "no initramfs found in kernel\n");
		return 1;
	}

	ret = extract_firmware(&cpio, name, &fw, &fw_len);
	if (ret) {
		fprintf(stderr, "%s%s not found in initramfs: %s\n", FW_DIR,
			name, strerror(-ret));
		free(cpio.data);
		return 1;
	}

	ret = write_file(argv[optind + 1], fw, fw_len);
	free(cpio.data);
	if (ret) {
		fprintf(stderr, "cannot write %s: %s\n", argv[optind + 1],
			strerror(-ret));
		return 1;
	}

	return 0;
}
