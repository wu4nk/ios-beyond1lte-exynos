import struct
a=open('89-bcmdhd_sta.bin_b1','rb').read(); b=open('117-bcmdhd_sta.bin_b1','rb').read(); RS=0x170000
def show(buf,addr,n=12): return ' '.join('%04x'%struct.unpack_from('<H',buf,addr-RS+2*i)[0] for i in range(n))
for nm,a89,base89,base117 in [('rssi_hook',0x231EAA,0x231DE0,0x2398C4),('recv_hook',0x231EB0,0x231DE0,0x2398C4),('recv_quit',0x23203C,0x231DE0,0x2398C4),('recv_back',0x231EB4,0x231DE0,0x2398C4)]:
    t=base117+(a89-base89)
    print(nm,hex(t)); print('  89 ',show(a,a89)); print('  117',show(b,t))
# BL decoder: find BL calls to target
def bls(buf,target):
    out=[]
    for off in range(0,len(buf)-4,2):
        h1,h2=struct.unpack_from('<HH',buf,off)
        if (h1&0xF800)==0xF000 and (h2&0xD000)==0xD000:
            S=(h1>>10)&1; imm10=h1&0x3ff; J1=(h2>>13)&1; J2=(h2>>11)&1; imm11=h2&0x7ff
            I1=1-(J1^S); I2=1-(J2^S)
            imm=(S<<24)|(I1<<23)|(I2<<22)|(imm10<<12)|(imm11<<1)
            if S: imm-=1<<25
            if RS+off+4+imm==target: out.append(RS+off)
    return out
print('BL to okc_attach 89:',[hex(x) for x in bls(a,0x271C00)])
print('BL to okc_attach 117:',[hex(x) for x in bls(b,0x279070)])
print('BL to tunables_init 89:',[hex(x) for x in bls(a,0x267594)])
