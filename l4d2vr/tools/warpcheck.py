# Checks the in-between movement maps (L4D2_WARP_DUMP): moves the previous frame by the map and compares it with
# the current one. usage: python -I warpcheck.py <folder with warp_0.bin ...> ; needs numpy and Pillow
import sys, os, struct, numpy as np
from PIL import Image
d=sys.argv[1]
def load(i):
    b=open(os.path.join(d,'warp_%d.bin'%i),'rb').read(); w,h,mw,mh=struct.unpack_from('<4I',b); bd=struct.unpack_from('<4f',b,16); cam=struct.unpack_from('<10f',b,32); old=struct.unpack_from('<10f',b,72)
    e=np.frombuffer(b,np.uint8,w*h*4,112).reshape(h,w,4)[:,:,2::-1].astype(np.float32); m=np.frombuffer(b,np.float16,mw*mh*4,112+w*h*4).reshape(mh,mw,4).astype(np.float32)
    x0=round(min(bd[0],bd[2])*w); x1=round(max(bd[0],bd[2])*w); y0=round(min(bd[1],bd[3])*h); y1=round(max(bd[1],bd[3])*h)
    return e[y0:y1,x0:x1],m,cam,old
def samp(a,x,y):
    h,w=a.shape[:2]; x=np.clip(x,0,w-1.001); y=np.clip(y,0,h-1.001); i=x.astype(int); j=y.astype(int); fx=(x-i)[...,None]; fy=(y-j)[...,None]
    return (a[j,i]*(1-fx)+a[j,i+1]*fx)*(1-fy)+(a[j+1,i]*(1-fx)+a[j+1,i+1]*fx)*fy
n=0
while os.path.exists(os.path.join(d,'warp_%d.bin'%n)): n+=1
for i in range(1,n):
    if i%3==0: continue
    a,_,ca,_=load(i-1); b,m,cb,ob=load(i); h,w=b.shape[:2]; mh,mw=m.shape[:2]
    if max(abs(x-y) for x,y in zip(ca,ob))>1e-3: print(i,'frames not in a row'); continue
    Y,X=np.mgrid[0:h,0:w].astype(np.float32); v=samp(m,(X+.5)/w*mw-.5,(Y+.5)/h*mh-.5)
    def err(s):
        px=X-s*v[...,0]*w/2; py=Y-s*v[...,1]*h/2; ok=(px>=0)&(px<w-1)&(py>=0)&(py<h-1); return np.abs(samp(a,px,py)-b).mean(2),ok,px,py
    e1,ok,px,py=err(1); e0,_,_,_=err(0); e2,_,_,_=err(-1); sp=np.hypot(v[...,0]*w/2,v[...,1]*h/2)
    print('%d: moved by map %.1f px mean, %.1f max; turn %.2f deg, walk %.1f units | difference: unmoved %.2f, by map %.2f, by map backwards %.2f'%(i,sp.mean(),sp.max(),cb[4]-ob[4],np.hypot(cb[0]-ob[0],cb[1]-ob[1]),e0[ok].mean(),e1[ok].mean(),e2[ok].mean()))
    out=np.concatenate([b,samp(a,px,py),np.repeat(np.clip(e0*4,0,255)[...,None],3,2),np.repeat(np.clip(e1*4,0,255)[...,None],3,2)],1)
    Image.fromarray(out.astype(np.uint8)).resize((out.shape[1]//2,h//2)).save(os.path.join(d,'check_%d.png'%i))