"""Exercise the actual generated record_sq_doorbell with a host atomicAdd stub."""
import subprocess
import tempfile
from pathlib import Path
import build

SOURCE = r"""
#include <cassert>
#define __device__
static void atomicAdd(unsigned long long* p, unsigned long long n) { *p += n; }
#include "bam_io_profile.h"
int main() {
    uint64_t start[4]{}, finish[4]{}, offsets[1]{};
    unsigned long long counts[5]{};
    BamIoProfileView view{};
    view.publish_ns = start;
    view.publish_end = finish;
    view.ticket_count = 4;
    view.histogram_offsets = offsets;
    view.doorbell_counts = counts;
    BamIoProbe probe{&view, 0};
    probe.record_sq_doorbell(2, 2, 100, {100, 110});
    assert(start[1] == 100 && finish[1] == 110 && counts[2] == 1);
    BamIoDoorbellSample trace[4]{};
    view.sq_mmio = trace;
    probe.record_sq_doorbell(4, 2, 200, {200, 210});
    assert(start[3] == 200 && finish[3] == 210 && counts[2] == 2);
    assert(trace[3].timing.after_ns == 210 && trace[3].first == 2 && trace[3].end == 4);
}
"""
if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for name in ['include/bam_io_profile.h', 'include/page_cache.h',
                     'include/nvm_parallel_queue.h', 'benchmarks/block/io_profile.h']:
            p = root/name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(subprocess.check_output(['git','-C',build.ROOT/'bam','show',
                                                   build.REVS['baseline']+':'+name]))
        build.instrument(root)
        subprocess.run(['c++','-std=c++17','-I',root/'include','-x','c++','-','-o',root/'probe'],
                       input=SOURCE,text=True,check=True)
        subprocess.run([root/'probe'],check=True)
    print('PASS: SQ publication with MMIO trace disabled and enabled')
