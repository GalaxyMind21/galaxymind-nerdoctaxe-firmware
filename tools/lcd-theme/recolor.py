from PIL import Image
import numpy as np, sys, os
def recolor(path):
    im = Image.open(path).convert('RGBA')
    a = np.asarray(im).astype(np.float32)
    R,G,B,A = a[...,0],a[...,1],a[...,2],a[...,3]
    ex = G - np.maximum(R,B)
    t = np.clip((ex-15)/50.0,0,1)
    # orange target keeping luminance from G
    nR = np.clip(G*1.04,0,255); nG = np.clip(G*0.56,0,255); nB = np.clip(B*0.4,0,255)
    out = a.copy()
    out[...,0] = R*(1-t)+nR*t; out[...,1]=G*(1-t)+nG*t; out[...,2]=B*(1-t)+nB*t
    return Image.fromarray(out.astype(np.uint8),'RGBA')
if __name__=='__main__':
    os.makedirs('recolored',exist_ok=True)
    for f in sorted(os.listdir('stock')):
        recolor('stock/'+f).save('recolored/'+f)
    print('ok')
