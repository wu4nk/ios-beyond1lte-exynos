import sys,struct
a=open('89-bcmdhd_sta.bin_b1','rb').read(); b=open('117-bcmdhd_sta.bin_b1','rb').read()
RS=0x170000
def norm(buf):
    # thumb2: mask 32-bit BL/B.W immediates (hw1 0xF000-0xF7FF followed by hw2 with bit pattern 11x1x)
    hw=list(struct.unpack('<%dH'%(len(buf)//2),buf[:len(buf)//2*2])); out=[]; i=0
    while i<len(hw):
        h=hw[i]
        if (h&0xF800)==0xF000 and i+1<len(hw) and (hw[i+1]&0xD000)in(0xD000,0x9000,0xC000):
            out+=[0xF000,hw[i+1]&0xD000]; i+=2; continue
        if (h&0xF800)==0x4800: out.append(0x4800|(h&0x0700)); i+=1; continue  # ldr rN,[pc,#]
        out.append(h); i+=1
    return out
B=norm(b)
for name,addr in [(x.split('=')[0],int(x.split('=')[1],16)) for x in sys.argv[1:]]:
    off=(addr&~1)-RS
    for L in (24,16,12,8):
        pat=norm(a[off:off+L*2])
        hits=[]
        for j in range(0,len(B)-L):
            if B[j:j+L]==pat: hits.append(j)
            if len(hits)>3: break
        if len(hits)==1:
            print(name,hex(addr),'->',hex(RS+hits[0]*2+(addr&1)),'len',L); break
        if hits and L==8: print(name,hex(addr),'ambiguous',[hex(RS+h*2) for h in hits])
    else:
        if not hits: print(name,hex(addr),'no match')
