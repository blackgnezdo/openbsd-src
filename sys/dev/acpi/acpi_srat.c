/*	$OpenBSD$	*/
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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/endian.h>

#include <uvm/uvm.h>

#include <dev/acpi/acpireg.h>
#include <dev/acpi/acpivar.h>

/* Boot-time memory registration uses the ranges reported by the SRAT. */
void
acpi_pageq_domains(struct acpi_softc *sc)
{
	struct acpi_q *entry;
	const struct acpi_srat *srat;
	const uint8_t *record, *end;
	uint64_t base, length;
	uint32_t proximity, flags;

	SIMPLEQ_FOREACH(entry, &sc->sc_tables, q_next) {
		srat = entry->q_table;
		if (memcmp(srat->hdr.signature, SRAT_SIG, 4) != 0)
			continue;
		if (!uvm_pageq_domain_begin())
			continue;
		if (letoh32(srat->hdr.length) < sizeof(*srat)) {
			uvm_pageq_domain_reject();
			continue;
		}

		record = (const uint8_t *)(srat + 1);
		end = (const uint8_t *)srat + letoh32(srat->hdr.length);
		while (record < end) {
			if (end - record < 2 || record[1] < 2 ||
			    record[1] > end - record) {
				uvm_pageq_domain_reject();
				break;
			}
			/* Type 1 is the 40-byte Memory Affinity Structure. */
			if (record[0] == 1) {
				if (record[1] < 40) {
					uvm_pageq_domain_reject();
					break;
				}
				memcpy(&flags, record + 28, sizeof(flags));
				if (letoh32(flags) & 1) {
					memcpy(&proximity, record + 2,
					    sizeof(proximity));
					memcpy(&base, record + 8, sizeof(base));
					memcpy(&length, record + 16, sizeof(length));
					uvm_pageq_domain_range(letoh64(base),
					    letoh64(length), letoh32(proximity));
				}
			}
			record += record[1];
		}
	}
}
