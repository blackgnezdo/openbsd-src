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

/* SD provider geometry and per-request references. */
#ifndef _SCSI_SD_PROVIDER_H_
#define _SCSI_SD_PROVIDER_H_

#ifdef _KERNEL
struct buf;
struct vnode;
struct sd_provider;

/*
 * get, put and sync require the kernel lock. The mount keeps the device vnode
 * and underlying devices until put. A device reference alone cannot prevent a
 * geometry or queue change. The caller must hold the context when using an
 * accessor or calling enter. A successful enter retains a reference through
 * filesystem completion. A failed enter leaves the raw geometry untouched.
 * Neither enter nor leave sleeps. leave may run at IPL_BIO.
 */
struct sd_provider *sd_provider_get(struct vnode *);
void sd_provider_put(struct sd_provider *);
int sd_provider_ready(struct sd_provider *);
int sd_provider_enter(struct sd_provider *, struct buf *);
void sd_provider_leave(struct sd_provider *);
int sd_provider_sync(struct sd_provider *);
#endif
#endif
