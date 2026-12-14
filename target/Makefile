# DoIPlane target Makefile
#
# Host build (Linux/macOS/any POSIX) - simulator + unit tests, no QNX needed:
#   make host
# QNX 8.0 cross-build (after: source ~/qnx800/qnxsdp-env.sh):
#   make qnx            # x86_64, qcc -Vgcc_ntox86_64
#   make qnx ARCH=aarch64le
#
# Outputs:
#   build/host/doipd_host, build/host/test_uds_engine
#   build/qnx/doipd, build/qnx/uds_core, build/qnx/diagctl

CC ?= cc
HOST_CC ?= cc
QNX_CC ?= qcc
ARCH ?= x86_64
ifeq ($(ARCH),aarch64le)
QNX_VARIANT := gcc_ntoaarch64le
else
QNX_VARIANT := gcc_ntox86_64
endif

ROOT := .
INC := $(ROOT)/include
COMMON := $(ROOT)/common
HOST_OUT := build/host
QNX_OUT := build/qnx

WARN := -Wall -Wextra -Werror
HOST_CFLAGS := -std=c11 -O2 $(WARN) -D_POSIX_C_SOURCE=200809L -DDOIP_HOST_SIM -I$(INC)
QNX_CFLAGS := -O2 $(WARN) -I$(INC)
QNX_LIBS := -lsocket -lslog2

.PHONY: all host qnx test-host test-qnx clean

all: host

host: $(HOST_OUT)/doipd_host $(HOST_OUT)/test_uds_engine

$(HOST_OUT):
	mkdir -p $(HOST_OUT)

$(HOST_OUT)/doipd_host: doipd/doipd.c $(COMMON)/uds_engine.c $(COMMON)/uds_link_host.c $(COMMON)/platform.c $(INC)/doip.h $(INC)/uds.h $(INC)/uds_ipc.h $(INC)/uds_link.h | $(HOST_OUT)
	$(HOST_CC) $(HOST_CFLAGS) doipd/doipd.c $(COMMON)/uds_engine.c $(COMMON)/uds_link_host.c $(COMMON)/platform.c -o $@

$(HOST_OUT)/test_uds_engine: $(COMMON)/uds_engine.c $(ROOT)/../tests/test_uds_engine.c $(INC)/uds.h | $(HOST_OUT)
	$(HOST_CC) -std=c11 -O2 $(WARN) -I$(INC) $(COMMON)/uds_engine.c $(ROOT)/../tests/test_uds_engine.c -o $@

test-host: host
	$(HOST_OUT)/test_uds_engine

qnx: $(QNX_OUT)/doipd $(QNX_OUT)/uds_core $(QNX_OUT)/diagctl

$(QNX_OUT):
	mkdir -p $(QNX_OUT)

$(QNX_OUT)/doipd: doipd/doipd.c $(COMMON)/uds_link_qnx.c $(COMMON)/platform.c $(INC)/doip.h $(INC)/uds_ipc.h $(INC)/uds_link.h | $(QNX_OUT)
	$(QNX_CC) -V$(QNX_VARIANT) $(QNX_CFLAGS) doipd/doipd.c $(COMMON)/uds_link_qnx.c $(COMMON)/platform.c $(QNX_LIBS) -o $@

$(QNX_OUT)/uds_core: uds_core/uds_core.c $(COMMON)/uds_engine.c $(COMMON)/platform.c $(INC)/uds.h $(INC)/uds_ipc.h | $(QNX_OUT)
	$(QNX_CC) -V$(QNX_VARIANT) $(QNX_CFLAGS) uds_core/uds_core.c $(COMMON)/uds_engine.c $(COMMON)/platform.c $(QNX_LIBS) -o $@

$(QNX_OUT)/diagctl: diagctl/diagctl.c $(COMMON)/uds_link_qnx.c $(COMMON)/platform.c $(INC)/uds_link.h $(INC)/uds_ipc.h | $(QNX_OUT)
	$(QNX_CC) -V$(QNX_VARIANT) $(QNX_CFLAGS) diagctl/diagctl.c $(COMMON)/uds_link_qnx.c $(COMMON)/platform.c $(QNX_LIBS) -o $@

clean:
	rm -rf build
