from PIL import Image, ImageDraw, ImageFont, ImageFilter
import numpy as np, os
from recolor import recolor
ORB='/usr/share/fonts/truetype/sand-box/google/Orbitron/Orbitron-VariableFont_wght.ttf'
BAR='/usr/share/fonts/truetype/sand-box/google/Barlow Condensed/BarlowCondensed-Bold.ttf'
ORANGE=(247,147,26); WHITE=(240,240,240)
def orb(size, w='Black'):
    f=ImageFont.truetype(ORB,size)
    try: f.set_variation_by_name(w)
    except Exception as e: print('var',e, f.get_variation_names())
    return f
logo=Image.open('gm-logo.png').convert('RGBA')
_mk=Image.new('L',(96*4,96*4),0); ImageDraw.Draw(_mk).ellipse((2,2,96*4-3,96*4-3),fill=255); _mk=_mk.resize((96,96),Image.LANCZOS)
_a=np.minimum(np.asarray(logo)[...,3],np.asarray(_mk)); logo.putalpha(Image.fromarray(_a))
def inpaint_rows(im, box, lx, rx):
    a=np.asarray(im).astype(np.float32).copy()
    x0,y0,x1,y1=box
    for y in range(y0,y1):
        L=a[y,lx]; R=a[y,rx]
        for x in range(x0,x1):
            t=(x-lx)/(rx-lx); a[y,x]=L*(1-t)+R*t
    return Image.fromarray(a.astype(np.uint8),'RGBA')

def harmonic_fill(im, box, iters=4000):
    """Fill box with a smooth (Laplace) interpolation of the surrounding pixels -> no visible box."""
    a=np.asarray(im).astype(np.float32).copy()
    x0,y0,x1,y1=box
    sub=a[y0-1:y1+1,x0-1:x1+1].copy()
    h,w=sub.shape[:2]
    # init: linear blend of rows between left/right border
    for y in range(1,h-1):
        for x in range(1,w-1):
            t=x/(w-1); sub[y,x]=sub[y,0]*(1-t)+sub[y,-1]*t
    for _ in range(iters):
        sub[1:-1,1:-1]=0.25*(sub[:-2,1:-1]+sub[2:,1:-1]+sub[1:-1,:-2]+sub[1:-1,2:])
    a[y0-1:y1+1,x0-1:x1+1]=sub
    return Image.fromarray(np.clip(a,0,255).astype(np.uint8),'RGBA')
def inpaint_cols(im, box):
    # fill box by interpolating vertically between the rows just above and below,
    # so the baked-in background glow continues through the old logo area (no visible box)
    a=np.asarray(im).astype(np.float32).copy()
    x0,y0,x1,y1=box
    top=a[y0-1,x0:x1].copy(); bot=a[y1,x0:x1].copy()
    for y in range(y0,y1):
        t=(y-(y0-1))/float(y1-(y0-1))
        a[y,x0:x1]=top*(1-t)+bot*t
    return Image.fromarray(a.astype(np.uint8),'RGBA')
def wordmark(im, x, y, size, logo_size=None):
    d=ImageDraw.Draw(im)
    if logo_size:
        im.alpha_composite(logo.resize((logo_size,logo_size),Image.LANCZOS),(x,y))
        x+=logo_size+5
    f=orb(size)
    d.text((x,y+(logo_size or size)/2),'GALAXY',font=f,fill=WHITE,anchor='lm')
    w=d.textlength('GALAXY',font=f)
    d.text((x+w+3,y+(logo_size or size)/2),'MIND',font=f,fill=ORANGE,anchor='lm')
    return x
os.makedirs('out',exist_ok=True)
# mining: logo area is replaced; spinning lv_img (28px) sits at (14,23)
m=recolor('stock/miningscreen2.png')
m=harmonic_fill(m,(12,30,146,64))
d=ImageDraw.Draw(m)
f=orb(15); d.text((50,40),'GALAXY',font=f,fill=WHITE,anchor='lm'); d.text((50,57),'MIND',font=f,fill=ORANGE,anchor='lm')
fb=ImageFont.truetype(BAR,11); d.text((101,58),'FIRMWARE',font=fb,fill=(160,160,160),anchor='lm')
m.save('out/miningscreen2.png')
# settings: recolor only
recolor('stock/settingsscreen.png').save('out/settingsscreen.png')
recolor('stock/btcscreen.png').save('out/btcscreen.png')
recolor('stock/globalStats.png').save('out/globalStats.png')
# splash2 (credits)
s=recolor('stock/splashscreen2.png')
s=harmonic_fill(s,(4,8,180,62))
wordmark(s,12,18,15,logo_size=32)
s.save('out/splashscreen2.png')
# portal
p=recolor('stock/portalscreen.png')
p=harmonic_fill(p,(4,16,180,68))
wordmark(p,14,26,15,logo_size=32)
p.save('out/portalscreen.png')
# init splash: black + glow, spinning logo (96px lv_img at x=20,y=37) drawn in code
W,H=320,170
bg=Image.new('RGBA',(W,H),(0,0,0,255))
glow=Image.new('RGBA',(W,H),(0,0,0,0)); gd=ImageDraw.Draw(glow)
gd.ellipse((8,25,128,145),fill=(247,120,10,110)); glow=glow.filter(ImageFilter.GaussianBlur(22))
bg.alpha_composite(glow)
d=ImageDraw.Draw(bg)
d.rectangle((0,0,W,3),fill=ORANGE); d.rectangle((0,H-4,W,H),fill=ORANGE)
f=orb(24); d.text((128,58),'GALAXY',font=f,fill=WHITE,anchor='lm'); d.text((128,88),'MIND',font=f,fill=ORANGE,anchor='lm')
fb=ImageFont.truetype(BAR,15)
d.text((129,113),'FIRMWARE  ·  NERDOCTAXE GAMMA',font=fb,fill=(200,200,200),anchor='lm')
fs=ImageFont.truetype(BAR,12)
d.text((129,132),'Keeps hashing when hardware fails',font=fs,fill=ORANGE,anchor='lm')
d.text((W-6,H-12),'galaxymind.space',font=ImageFont.truetype(BAR,10),fill=(120,120,120),anchor='rm')
bg.convert('RGB').save('out/initscreen2.png')
# logos for lv_img (pre-sized, RGBA)
for n in (96,28):
    logo.resize((n,n),Image.LANCZOS).save('out/gm_logo_%d.png'%n)
print('done')
