/*
 * diagctl.c - local maintenance CLI for the QNX uds_core service.
 *
 * Talks to uds_core over the same native QNX message-passing channel as doipd:
 *   diagctl status
 *   diagctl inject-dtc 0x123456 [status]
 *   diagctl clear-dtc
 */
#include "platform.h"
#include "uds_link.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage:\n"
            "  %s status\n"
            "  %s inject-dtc <0xRRGGBB> [status-hex, default 09]\n"
            "  %s clear-dtc\n",
            argv0, argv0, argv0);
}

int main(int argc, char **argv)
{
    uds_link_t *link;
    int rc = 0;

    doip_log_init("diagctl");
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(argv[0]);
        return 2;
    }
    link = uds_link_create();
    if (link == NULL) {
        fprintf(stderr, "diagctl: out of memory\n");
        return 1;
    }
    if (strcmp(argv[1], "status") == 0) {
        char buf[2048];
        int n = uds_link_status(link, buf, sizeof(buf));
        if (n < 0) {
            fprintf(stderr, "diagctl: cannot reach uds_core (is it running?)\n");
            rc = 1;
        } else {
            printf("%s\n", buf);
        }
    } else if (strcmp(argv[1], "inject-dtc") == 0) {
        unsigned long code;
        unsigned long status = 0x09ul;
        char *end = NULL;
        if (argc < 3) {
            usage(argv[0]);
            uds_link_destroy(link);
            return 2;
        }
        code = strtoul(argv[2], &end, 16);
        if (end == argv[2] || code > 0xFFFFFFul) {
            fprintf(stderr, "diagctl: invalid 24-bit DTC code '%s'\n", argv[2]);
            uds_link_destroy(link);
            return 2;
        }
        if (argc >= 4) {
            status = strtoul(argv[3], &end, 16);
            if (end == argv[3] || status > 0xFFul) {
                fprintf(stderr, "diagctl: invalid DTC status '%s'\n", argv[3]);
                uds_link_destroy(link);
                return 2;
            }
        }
        if (uds_link_inject_dtc(link, (uint32_t)code, (uint8_t)status) != 0) {
            fprintf(stderr, "diagctl: uds_core rejected the DTC injection\n");
            rc = 1;
        } else {
            printf("injected DTC 0x%06lX status 0x%02lX via QNX native IPC\n", code, status);
        }
    } else if (strcmp(argv[1], "clear-dtc") == 0) {
        if (uds_link_clear_dtcs(link) != 0) {
            fprintf(stderr, "diagctl: uds_core rejected clear-dtc\n");
            rc = 1;
        } else {
            printf("cleared all DTCs via QNX native IPC\n");
        }
    } else {
        usage(argv[0]);
        rc = 2;
    }
    uds_link_destroy(link);
    return rc;
}
