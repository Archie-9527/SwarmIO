/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SWARMIO_READ_FTL_H
#define SWARMIO_READ_FTL_H

#include "common.h"

struct seq_file;
struct read_ftl;

int read_ftl_configure(struct swarmio_cfg *cfg, bool *enabled);
int read_ftl_init_namespace(struct swarmio_nvme_ns *ns, struct nvme_vdev *dev);
void read_ftl_remove_namespace(struct swarmio_nvme_ns *ns);
void rftl_reset(struct read_ftl *ftl);
void read_ftl_show(struct seq_file *out, struct read_ftl *ftl);

#endif
