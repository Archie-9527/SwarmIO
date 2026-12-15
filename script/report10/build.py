"""Build isolated sources, never switch the user's BaM working tree."""
from pathlib import Path
import os, subprocess as sp, sys, shutil, json, argparse
ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'script/baseline'))
import benchmark
WORK=ROOT/'bam/build-report10'
REVS={'baseline':'83fd1f7','async':'59d370c'}

def replace(s,before,after):
    if s.count(before)!=1:
        raise ValueError(f"Expected one occurrence of {before!r}, found {s.count(before)}")
    return s.replace(before,after)

def instrument(root):
    # Only the profiling source tree gets this instrumentation.
    p=root/'include/bam_io_profile.h'
    fields='cid_begin cid_end built ticket_end poll_begin poll_end scan_rounds'.split()
    s=replace(p.read_text(),'struct BamIoSample {','struct BamIoSample {\n    uint64_t '+', '.join(fields)+';')
    s=replace(s,'uint64_t* publish_ns;', 'uint64_t* publish_ns;\n    uint64_t* publish_end;')
    s=replace(s,'view->publish_ns[index] = timestamp;', '''view->publish_ns[index] = timestamp;
            view->publish_end[index] = timing.after_ns;''')
    # A timed publication is needed even when full MMIO tracing is disabled.
    # Only the optional per-batch trace depends on the sq_mmio allocation.
    s=replace(s,'if (timing.before_ns != 0)', 'if (view->sq_mmio && timing.before_ns != 0)')
    p.write_text(s)

    p=root/'include/page_cache.h'
    pre,body=p.read_text().split('inline __device__ void read_data(',1)
    body,post=body.split('inline __device__ void write_data(',1)
    line='    uint16_t cid = get_cid(&(qp->sq));'
    body=replace(body,line,'''#ifdef BAM_IO_PROFILE
    const auto cid_begin = bam_io_timestamp();
#endif
'''+line+'''
#ifdef BAM_IO_PROFILE
    const auto cid_end = bam_io_timestamp();
#endif''')
    body=replace(body,'    BamIoProbe main_probe{profile, profile_queue};','''    const auto built = bam_io_timestamp();
    BamIoProbe main_probe{profile, profile_queue};
    main_probe.sample.cid_begin = cid_begin;
    main_probe.sample.cid_end = cid_end;
    main_probe.sample.built = built;''')
    p.write_text(pre+'inline __device__ void read_data('+body+'inline __device__ void write_data('+post)

    p=root/'include/nvm_parallel_queue.h'
    s=replace(p.read_text(),'''    if (probe)
        probe->select_ticket(ticket, ticket_start_ns);''','''    if (probe) {
        probe->sample.ticket_end = bam_io_timestamp();
        probe->select_ticket(ticket, ticket_start_ns);
    }''')
    # Measure every publishing batch, including batches published by unselected peers.
    s=replace(s,'''if (probe->view->sq_mmio)
                                mmio = issue;''','mmio = issue;')
    s=replace(s,'else if (in_window && probe->view->sq_mmio)', 'else if (in_window)')
    s=replace(s,'''                if (sampled)
                    probe->record_completion(bam_io_timestamp() - poll_start_ns,
                                             phase_misses, other_cids, cpl_entry >> 17);''','''                if (sampled) {
                    const auto end_ns = bam_io_timestamp();
                    probe->sample.poll_begin = poll_start_ns;
                    probe->sample.poll_end = end_ns;
                    probe->sample.scan_rounds = j + 1;
                    probe->record_completion(end_ns - poll_start_ns,
                                             phase_misses, other_cids, cpl_entry >> 17);
                }''')
    p.write_text(s)
    p=root/'benchmarks/block/io_profile.h'
    s=replace(p.read_text(),'BufferPtr samples, publish_times,','BufferPtr samples, publish_ends, publish_times,')
    s=replace(s,'view.publish_ns = static_cast', '''publish_ends = allocate<uint64_t>(queues.size() * ticket_count, gpu);
        view.publish_end = static_cast<uint64_t*>(publish_ends.get());
        view.publish_ns = static_cast''')
    s=replace(s,'auto times = read_buffer(view.publish_ns,','''auto ends = read_buffer(view.publish_end, queues.size() * view.ticket_count);
        auto times = read_buffer(view.publish_ns,''')
    s=replace(s,'uint64_t next_publication = 0;', 'uint64_t next_publication = 0, next_end = 0;')
    s=replace(s,'uint64_t& timestamp = times[time_base + i - 1];','''uint64_t& ended = ends[time_base + i - 1];
                if (ended) next_end = ended;
                else ended = next_end;
                uint64_t& timestamp = times[time_base + i - 1];''')
    s=replace(s,'req_out << \'\\n\';\n        auto db_out','req_out << ",'+','.join(fields)+',db_end,sq_path" << \'\\n\';\n        auto db_out')
    key='<< sample.cq_mmio_ns;'
    s=replace(s,key+'',key+'\n                req_out '+''.join("<< ',' << sample."+f+' ' for f in fields)+"<< ',' << ends[time_base + relative] << ',' << sample.sq_lock_path;")
    p.write_text(s)

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--stage-only',action='store_true')
    parser.add_argument('--profile-only',action='store_true',help='Rebuild only the report instrumentation')
    args=parser.parse_args()
    WORK.mkdir(exist_ok=True)
    meta={}
    if args.profile_only and not args.stage_only:
        meta=json.loads((WORK/'versions.json').read_text())
        if not all(meta.get(k,'').startswith(v) for k,v in REVS.items()):
            raise ValueError('Run a full build to match the pinned revisions')
    for kind in (('profile',) if args.profile_only else ('baseline','profile','async')):
        rev=REVS['async' if kind=='async' else 'baseline']
        src=WORK/('src-'+kind)
        dest=WORK/kind
        src.mkdir(exist_ok=True)
        commit=sp.check_output(['git','-C',str(ROOT/'bam'),'rev-parse',rev+'^{commit}'],text=True).strip()
        with sp.Popen(['git','-C',str(ROOT/'bam'),'archive',commit],stdout=sp.PIPE) as proc:
            sp.run(['tar','-xf','-','-C',str(src)],stdin=proc.stdout,check=True)
            if proc.wait(): raise RuntimeError('git archive failed')
        if kind!='async':
            block=src/'benchmarks/block'
            p=block/'main.cu'
            p.write_text(benchmark.author_source(p.read_text()))
            shutil.copyfile(ROOT/'script/baseline/benchmark_checks.cuh',block/'benchmark_checks.cuh')
            queue=(src/'include/nvm_parallel_queue.h').read_text()
            if '(++spins & 4095) == 0' not in queue: raise ValueError('Unexpected fault interval')
            if kind=='profile': instrument(src)
        print('Prepared',kind,commit,flush=True)
        if args.stage_only: continue
        if kind=='profile': (src/'benchmarks/block/main.cu').touch()
        cuda=Path(os.getenv('CUDA_ROOT','/usr/local/cuda-13.2'))
        cccl=os.getenv('CCCL',str(cuda/'include/cccl'))
        arch=os.getenv('CUDA_ARCH','120')
        target='async-io-benchmark-module' if kind=='async' else 'block-benchmark-module'
        sp.run(['cmake','-S',src,'-B',dest,'-Dno_module=ON','-Dno_smartio=ON','-DCMAKE_BUILD_TYPE=Release',
                '-DBAM_IO_PROFILE='+('ON' if kind=='profile' else 'OFF'),
                f'-DCMAKE_CUDA_ARCHITECTURES={arch}',f'-DCMAKE_CUDA_COMPILER={cuda}/bin/nvcc',
                f'-DCUDA_NVCC_EXECUTABLE={cuda}/bin/nvcc',f'-DCUDA_TOOLKIT_ROOT_DIR={cuda}',
                f'-Dcuda_cccl_include={cccl}'],check=True)
        sp.run(['cmake','--build',dest,'--target',target,'--parallel',os.getenv('JOBS','4')],check=True)
        meta[kind]=commit
    if not args.stage_only: (WORK/'versions.json').write_text(json.dumps(meta,indent=2))
if __name__=='__main__': main()
