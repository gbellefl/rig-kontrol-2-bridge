import array, statistics, math, sys
from pathlib import Path
def read(path):
    x=array.array('f')
    x.frombytes(Path(path).read_bytes())
    return x
for size in sys.argv[1:]:
    ref=read(f'buffer-{size}-emitted.raw')
    signal=read(f'buffer-{size}-capture.raw')[::2]
    offsets=[]
    for sec in (3,5,7,9,12,14,16,18,21,23,25,27):
        start=48000*sec
        def onset(data):
            threshold=0.08*max(map(abs,data[start:start+22050]))
            return next(i for i in range(start,start+10000) if abs(data[i])>threshold)
        a,b=onset(ref),onset(signal)
        # Restrict correlation to the attack, where phase is unambiguous.
        x=ref[a-220:a+3400]
        def score(lag):
            y=signal[a-220+lag:a+3400+lag]
            return sum(i*j for i,j in zip(x,y))/math.sqrt(sum(i*i for i in x)*sum(j*j for j in y))
        shift=max(range(b-a-32,b-a+33),key=score)
        print(size,sec,shift,round(shift/48,3),round(score(shift),3))
        offsets.append(shift)
    print('Median, min, max in ms:',[round(v/48,3) for v in (statistics.median(offsets),min(offsets),max(offsets))])
