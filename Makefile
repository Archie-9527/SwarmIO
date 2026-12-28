# SPDX-License-Identifier: GPL-2.0

KERNELDIR ?= /lib/modules/$(shell uname -r)/build
MODDIR ?= /lib/modules/$(shell uname -r)/extra

max_queues ?= 64
max_fetch_sqes ?= 1024
worker_queue_size ?= 4096
coalesce_sqe ?= n
prefetch_sqe ?= n
skip_io ?= n
batch_worker_dma ?= n
use_cont_qid ?= n
assign_worker_rr ?= n
use_committer ?= n
profile_req ?= n
use_agg_timing_update ?= y
use_cas_timing_update ?= n
use_disp_dma ?= y
use_worker_dma ?= y

# Linux 6.8 writes external-module objects under M=. Keep directories real
# and link individual inputs so nested objects never land in the source tree.
source_dirs := src src/ftl nvmev dsa
sources := $(wildcard $(addsuffix /*.c,$(source_dirs)))
inputs := Kbuild $(sources) $(wildcard $(addsuffix /*.h,$(source_dirs)))
module_dir := $(CURDIR)/build

.DEFAULT_GOAL := default
.PHONY: default install clean
ifeq ($(SWARMIO_STAGED),1)
# The baseline experiment runner already exports a private build tree.
module_dir := $(CURDIR)
else
default: $(addprefix build/,$(inputs))

$(addprefix build/,$(inputs)): build/%: % | prepare-build
	@ln -s "$(abspath $<)" "$@"
endif

.PHONY: prepare-build check-build-dirs
check-build-dirs:
	@for dir in build $(addprefix build/,$(source_dirs)); do \
		if test -L "$$dir"; then echo "Unexpected symlink: $$dir" >&2; exit 1; fi; \
	done

prepare-build: check-build-dirs
	@mkdir -p $(addprefix build/,$(source_dirs))

default:
	$(MAKE) -C $(KERNELDIR) M=$(module_dir) \
			NR_MAX_IO_QUEUE=$(max_queues) \
			NR_MAX_FETCH_SQE=$(max_fetch_sqes) \
			NR_WORKER_QUEUE_SIZE=$(worker_queue_size) \
			CONFIG_SWARMIO_WORKER_SKIP_IO=$(skip_io) \
			CONFIG_SWARMIO_WORKER_BATCH_IO=$(batch_worker_dma) \
			CONFIG_SWARMIO_DISP_PREFETCH_SQE=$(prefetch_sqe) \
			CONFIG_SWARMIO_DISP_COALESCE_SQE=$(coalesce_sqe) \
			CONFIG_SWARMIO_DISP_ASSIGN_QID_CONT=$(use_cont_qid) \
			CONFIG_SWARMIO_DISP_ALLOC_WORKER_RR=$(assign_worker_rr) \
			CONFIG_SWARMIO_DMA_DISPATCHER=$(use_disp_dma) \
			CONFIG_SWARMIO_DMA_WORKER=$(use_worker_dma) \
			CONFIG_SWARMIO_AGGREGATED_TIMING_UPDATE=$(use_agg_timing_update) \
			CONFIG_SWARMIO_ATOMIC_CAS_TIMING_UPDATE=$(use_cas_timing_update) \
			CONFIG_SWARMIO_COMMIT=$(use_committer) \
			CONFIG_SWARMIO_PROFILE_REQ=$(profile_req) \
			modules

install: default
	@mkdir -p $(MODDIR)
	cp $(module_dir)/swarmio.ko $(MODDIR)/swarmio.ko
	depmod -a

# Also clean artifacts from pre-build/ versions, without running kernel
# clean over the whole repository (which contains independently built BaM).
objects := $(sources:.c=.o) swarmio.o swarmio.mod.o
outputs := $(objects) swarmio.ko swarmio.mod swarmio.mod.c Module.symvers modules.order swarmio.S
generated := $(outputs) $(foreach f,$(outputs),$(dir $(f)).$(notdir $(f)).cmd) \
             $(foreach f,$(objects),$(dir $(f)).$(notdir $(f)).d)
clean: check-build-dirs
	@rm -f $(generated)
	@if test -L build/Kbuild; then \
		rm -f $(addprefix build/,$(generated)) || exit 1; \
		for f in $(addprefix build/,$(inputs)); do \
			if test -L "$$f"; then rm -f "$$f" || exit 1; fi; \
		done; \
		rmdir build/src/ftl build/src build/nvmev build/dsa build 2>/dev/null || :; \
	fi

.PHONY: cscope
cscope:
		cscope -b -R
		ctags *.[ch]

.PHONY: tags
tags: cscope

.PHONY: format
format:
	clang-format -i src/*.[ch] nvmev/*.[ch] dsa/*.[ch]

.PHONY: dis
dis:
	objdump -d -S $(module_dir)/swarmio.ko > $(module_dir)/swarmio.S
