/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* Serve a private FFS image. Reject one write to a known file-data sector. */
#include <sys/types.h>
#include <sys/endian.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <scsi/scsi_all.h>
#include <scsi/scsi_disk.h>
#include <dev/vscsivar.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SECTOR 512

static unsigned char *image;
static size_t image_len, data_offset, fault_offset;
static int adapter, failed, snapshot;

static void
transfer(int tag, void *buf, size_t len, unsigned long op)
{
	struct vscsi_ioc_data data = { .tag = tag, .data = buf, .datalen = len };

	if (ioctl(adapter, op, &data) == -1)
		err(1, "vscsi data");
}

static int
request(struct vscsi_ioc_i2t *req)
{
	const unsigned char *cmd = (const unsigned char *)&req->cmd;
	unsigned char reply[36] = {0};
	uint64_t lba;
	size_t off, len = req->datalen, n;
	uint32_t word;
	uint64_t wide;

	switch (cmd[0]) {
	case INQUIRY:
		if (cmd[1] & SI_EVPD)
			return (SKEY_ILLEGAL_REQUEST);
		reply[2] = 2;	/* SCSI-2 direct-access disk */
		reply[3] = 2;
		reply[4] = sizeof(reply) - 5;
		memcpy(reply + 8, "OpenBSD UPC isolation   0001", 28);
		n = sizeof(reply);
		break;
	case READ_CAPACITY:
		word = htobe32(image_len / SECTOR - 1);
		memcpy(reply, &word, sizeof(word));
		word = htobe32(SECTOR);
		memcpy(reply + 4, &word, sizeof(word));
		n = 8;
		break;
	case TEST_UNIT_READY:
	case START_STOP:
	case SYNCHRONIZE_CACHE:
		return (0);
	case READ_COMMAND:
	case WRITE_COMMAND:
		lba = ((cmd[1] & 0x1f) << 16) | (cmd[2] << 8) | cmd[3];
		goto disk_io;
	case READ_10:
	case WRITE_10:
	case READ_12:
	case WRITE_12:
		memcpy(&word, cmd + 2, sizeof(word));
		lba = be32toh(word);
		goto disk_io;
	case READ_16:
	case WRITE_16:
		memcpy(&wide, cmd + 2, sizeof(wide));
		lba = be64toh(wide);
 disk_io:
		if (lba >= image_len / SECTOR)
			return (SKEY_ILLEGAL_REQUEST);
		off = lba * SECTOR;
		if (len > image_len - off)
			return (SKEY_ILLEGAL_REQUEST);
		if (req->direction == VSCSI_DIR_READ)
			transfer(req->tag, image + off, len, VSCSI_DATA_READ);
		else {
			if (snapshot && !failed && off <= data_offset &&
			    len > data_offset - off) {
				struct pollfd pfd = { .fd = 4, .events = POLLIN };
				char release;
				int released;

				failed = 1;
				released = write(3, "x", 1) == 1 &&
				    poll(&pfd, 1, 90000) == 1 &&
				    read(4, &release, 1) == 1;
				transfer(req->tag, image + off, len,
				    VSCSI_DATA_WRITE);
				if (off != data_offset || len != 16384)
					return (SKEY_ILLEGAL_REQUEST);
				for (n = 0; n < len; n++)
					if (image[off + n] != 0x41 + n / 4096)
						return (SKEY_MEDIUM_ERROR);
				if (!released)
					warnx("snapshot release timed out");
				else
					puts("held write persisted first 16384 bytes");
				fflush(stdout);
				return (0);
			}
			if (!snapshot && !failed && off <= fault_offset &&
			    len > fault_offset - off) {
				failed = 1;
				printf("reject WRITE %llu %zu\n",
				    (unsigned long long)lba, len);
				printf("one medium error at file-data sector %zu\n",
				    fault_offset / SECTOR);
				fflush(stdout);
				return (SKEY_MEDIUM_ERROR);
			}
			transfer(req->tag, image + off, len, VSCSI_DATA_WRITE);
			if (!snapshot && failed && off < data_offset + 16384 &&
			    off + len > data_offset) {
				printf("retry WRITE %llu %zu\n",
				    (unsigned long long)lba, len);
				fflush(stdout);
			}
		}
		return (0);
	default:
		return (SKEY_ILLEGAL_REQUEST);
	}
	transfer(req->tag, reply, len < n ? len : n, VSCSI_DATA_READ);
	return (0);
}

int
main(int argc, char **argv)
{
	struct vscsi_ioc_devevent probe = { .target = 1, .lun = 0 };
	struct vscsi_ioc_i2t req;
	struct vscsi_ioc_t2i result;
	struct pollfd pfd;
	struct stat st;
	unsigned char marker[SECTOR], *match;
	int fd, sense;
	const char *why;
	int sector = 0;

	if (argc != 3 && argc != 4)
		errx(1, "usage: vscsidisk disk-image page-marker [sector-in-block]");
	if (argc == 4 && strcmp(argv[3], "snapshot") == 0)
		snapshot = 1;
	else if (argc == 4) {
		sector = strtonum(argv[3], 0, 31, &why);
		if (why != NULL)
			errx(1, "invalid sector: %s", why);
	}

	if ((fd = open(argv[1], O_RDONLY)) == -1 || fstat(fd, &st) == -1)
		err(1, "%s", argv[1]);
	if (!S_ISREG(st.st_mode) || st.st_size != 16 * 1024 * 1024)
		errx(1, "expected 16 MiB regular image");
	image_len = st.st_size;
	image = mmap(NULL, image_len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (image == MAP_FAILED)
		err(1, "mmap");
	close(fd);

	if ((fd = open(argv[2], O_RDONLY)) == -1 ||
	    read(fd, marker, sizeof(marker)) != sizeof(marker))
		errx(1, "cannot read file-data marker");
	close(fd);
	match = memmem(image, image_len, marker, sizeof(marker));
	if (match == NULL || (match - image) % SECTOR != 0 ||
	    memmem(match + 1, image_len - (match + 1 - image), marker,
	    sizeof(marker)) != NULL)
		errx(1, "file-data marker must be unique and sector-aligned");
	data_offset = match - image;
	if (image_len - data_offset < 16384)
		errx(1, "fixture block exceeds disk image");
	fault_offset = data_offset + sector * SECTOR;
	printf("backing data sector %zu\n", data_offset / SECTOR);
	fflush(stdout);

	if ((adapter = open("/dev/vscsi0", O_RDWR)) == -1)
		err(1, "open /dev/vscsi0");
	if (ioctl(adapter, VSCSI_REQPROBE, &probe) == -1)
		err(1, "probe");
	pfd.fd = adapter;
	pfd.events = POLLIN;

	for (;;) {
		if (poll(&pfd, 1, -1) == -1)
			err(1, "poll");
		if (ioctl(adapter, VSCSI_I2T, &req) == -1) {
			if (errno == EAGAIN)
				continue;
			err(1, "vscsi request");
		}
		memset(&result, 0, sizeof(result));
		result.tag = req.tag;
		sense = request(&req);
		if (sense != 0) {
			result.status = VSCSI_STAT_SENSE;
			result.sense.error_code = SSD_ERRCODE_CURRENT;
			result.sense.flags = sense;
			result.sense.extra_len = sizeof(result.sense) - 8;
			result.sense.add_sense_code =
			    sense == SKEY_MEDIUM_ERROR ? 0x0c : 0x20;
		}
		if (ioctl(adapter, VSCSI_T2I, &result) == -1)
			err(1, "vscsi completion");
	}
}
