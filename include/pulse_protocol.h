/*
 * include/pulse_protocol.h -- QNX-Pulse shared telemetry protocol (Phase 1).
 *
 * Single source of truth for everything that crosses the /dev/pulse boundary:
 * the event record clients submit, the counters the resource manager reports
 * back, and the devctl() commands that carry them. Both pulsed (the server) and
 * pulse_stress (the client) include this header, so the wire format cannot
 * drift between them.
 *
 * The types and the pure helpers live in pulse_core.h, which has no QNX
 * dependency and is therefore unit-tested on a host compiler (`make test`,
 * .github/workflows/ci.yml). This header adds the part that genuinely needs
 * QNX -- <devctl.h> and the __DIOT/__DIOF command encoding -- and keeps the
 * QNX-only guard so a host build of the product still fails loudly.
 *
 * devctl() direction follows QNX convention:
 *   __DIOT  data flows to the device      (client -> pulsed: submit an event)
 *   __DIOF  data flows from the device    (pulsed -> client: read counters)
 */
#ifndef QNX_PULSE_PROTOCOL_H
#define QNX_PULSE_PROTOCOL_H

#ifndef __QNX__
#error "pulse_protocol.h requires the QNX SDP 8.0 toolchain (qcc -Vgcc_ntox86_64)."
#endif

#include <devctl.h> /* __DIOT / __DIOF */

#include "pulse_core.h"

/* --------------------------------------------------------------------------
 * devctl() commands
 * ------------------------------------------------------------------------ */
#define PULSE_DCMD_CLASS 'P'

/* Submit one pulse_event_t. The client passes the struct by value (nbytes must
 * be sizeof(pulse_event_t)); no data is returned. */
#define DCMD_PULSE_EMIT __DIOT(PULSE_DCMD_CLASS, 1, pulse_event_t)

/* Read the aggregate counters. The client passes a pulse_summary_t buffer;
 * nbytes must be sizeof(pulse_summary_t) or the request is refused with EINVAL
 * rather than truncated. */
#define DCMD_PULSE_SNAPSHOT __DIOF(PULSE_DCMD_CLASS, 2, pulse_summary_t)

/* A negative array size fails the build if the record ever outgrows the reply
 * buffer pulsed allocates for a devctl() message (resmgr_attr_t.msg_max_size,
 * 2048 bytes). Guards against someone extending pulse_event_t carelessly. */
typedef char pulse_event_fits_in_msg_max[(sizeof(pulse_event_t) <= 128u) ? 1 : -1];

#endif /* QNX_PULSE_PROTOCOL_H */
