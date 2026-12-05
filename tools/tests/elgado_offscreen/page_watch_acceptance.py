from pathlib import Path
import re,json,sys
def fields(line):return dict(item.split('=',1) for item in line.split()[1:])
def summarize(directory,tag):
    lines=(directory/(tag+'-full.txt')).read_text(encoding='utf8',errors='replace').splitlines()
    rows=[fields(l) for l in lines if l.startswith('NEXT block=')]
    tails={r['kind']:r for l in lines if l.startswith('LOOK_TAIL ') for r in [fields(l)]}
    assert len(rows) and any(l=='NEXT_DONE errors=0' for l in lines)
    n=sum(int(r['n']) for r in rows)
    assert n>=1536 and set(tails)=={'critical','commands','frame'} and all(int(t['n'])==n for t in tails.values())
    mean=lambda k:sum(int(r['n'])*float(r[k]) for r in rows)/n
    draws=mean('draws')
    cmdcycles=sum(int(r['cmd_cycles'])*int(r['cmd_enabled'])/int(r['cmd_running']) for r in rows)
    counter=(directory/(tag+'-process-cycles.txt')).read_text().splitlines()
    cycles=int(next(v for v in counter if ',cpu-cycles:u,' in v).split(',')[0])
    duration=float(next(v for v in counter if v.startswith('Total test time,')).split(',')[1])
    # Window accounting in full log: consecutive PAGE_CHECK points are spaced by 40 frames (8 warm + 32 measured).
    pages=[fields(l) for l in lines if l.startswith('PAGE_CHECK ')]
    pg={}
    if len(pages)>1:
        for k in pages[0]:
            total=int(pages[-1][k])-int(pages[0][k]) if k in ('protects','faults') else sum(int(p[k]) for p in pages[1:])
            pg[k]=round(total/(40*(len(pages)-1)),2)
    return { 'frames':n,'means_ms':{k:round(mean(k),4) for k in ['critical_ms','commands_ms','cmdwall_ms','frame_ms','process_ms']},'draws_per_frame':round(draws,2),'cycles_per_draw_commands':round(cmdcycles/(draws*n)), 'effective_command_GHz':round(cmdcycles/(n*mean('commands_ms')*1e6),3),'percentiles_ms':{k:{p:float(v) if p.endswith('_ms') else int(v) for p,v in r.items() if p not in ('kind','n')} for k,r in tails.items()},'process_user_cycles':cycles,'counter_seconds':duration,'page_checks_per_frame':pg}
if __name__=='__main__':
    w=Path.cwd()
    tags=sys.argv[1:] or sorted(p.name.removesuffix('-process-cycles.txt') for p in w.glob('*-process-cycles.txt'))
    if not tags:raise SystemExit('No independent runs found')
    data={tag:summarize(w,tag) for tag in tags}
    (w/'acceptance.json').write_text(json.dumps(data,indent=2)+'\n')
    for tag,s in data.items():print(tag,s['means_ms'],s['cycles_per_draw_commands'],s['effective_command_GHz'],round(s['process_user_cycles']/1e9,2),s['page_checks_per_frame'])
