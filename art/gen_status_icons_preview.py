import math, re, sys
from PIL import Image, ImageDraw
W=200
def blank(): return Image.new('1',(W,W),1)
def px(im,x,y):
    if 0<=x<W and 0<=y<W: im.putpixel((x,y),0)
def battery(im,pct=70,bolt=False):
    x,y,w,h=166,6,26,12
    d=ImageDraw.Draw(im); d.rectangle([x,y,x+w-1,y+h-1],outline=0)
    d.rectangle([x+w,y+3,x+w+1,y+h-4],fill=0)
    f=(w-4)*pct//100
    if f>0: d.rectangle([x+2,y+2,x+2+f-1,y+h-3],fill=0)
def wifi(im,level,x0=17,y0=19):
    # dot + 3 arcs, 90 degree fan. level 1-4 = arcs filled; unfilled arcs drawn 1px.
    radii=[6,10,14]
    for yy in range(y0-16,y0+1):
        for xx in range(x0-16,x0+17):
            dx,dy=xx-x0,y0-yy
            if dy<0: continue
            r=math.hypot(dx,dy)
            if abs(dx)>dy*1.0 or dy<1: continue  # 45..135 degrees
            if r<=2.2:
                if level>0: px(im,xx,yy)
                continue
            for i,R in enumerate(radii):
                on = level>=i+2
                if on and R-1.3<=r<R+0.9: px(im,xx,yy)
                elif not on and abs(r-R)<0.5 and (xx+yy)%2==0: px(im,xx,yy)
def unsent(im,x=36,y=6):
    # small up-arrow into a tray: "waiting to send"
    d=ImageDraw.Draw(im)
    d.line([x+5,y+1,x+5,y+8],fill=0,width=1); d.line([x+4,y+1,x+4,y+8],fill=0)
    d.polygon([(x+1,y+4),(x+4,y),(x+5,y),(x+8,y+4)],fill=0)
    d.line([x,y+8,x,y+11],fill=0); d.line([x,y+11,x+9,y+11],fill=0); d.line([x+9,y+8,x+9,y+11],fill=0)
def capy(im,src,name,ox=56,oy=40):
    s=open(src).read()
    m=re.search(r'%s\[\] PROGMEM = \{([^}]*)\}'%name,s)
    data=[int(v,16) for v in m.group(1).split(',') if v.strip()]
    bw=(88+7)//8
    for y in range(88):
        for x in range(88):
            if data[y*bw+x//8] & (0x80>>(x%8)): px(im,ox+x,oy+y)
src=sys.argv[1]; out=sys.argv[2]
tiles=[]
for lvl in (0,1,2,3,4):
    im=blank(); wifi(im,lvl); battery(im); tiles.append((f"signal {lvl}/4" if lvl else "no signal yet / no Wi-Fi",im))
im=blank(); wifi(im,3); unsent(im); battery(im,45); tiles.append(("unsent waiting",im))
im=blank(); battery(im,70); capy(im,src,'capy_ready'); wifi(im,3)
ImageDraw.Draw(im).text((78,140),"CAPPY",fill=0); tiles.append(("home (text not to scale)",im))
# top strip zoom sheet: crop top 26px of each, scale 4x
S=4; sheet=Image.new('RGB',(W*S, (26*S+18)*6+ (W*2+18)),'white')
d=ImageDraw.Draw(sheet); y=0
for label,im in tiles[:6]:
    d.text((4,y+2),label,fill='black')
    crop=im.crop((0,0,W,26)).convert('RGB').resize((W*S,26*S),Image.NEAREST)
    sheet.paste(crop,(0,y+16)); d.rectangle([0,y+16,W*S-1,y+16+26*S-1],outline=(200,200,200))
    y+=26*S+18
label,im=tiles[6]; d.text((4,y+2),label,fill='black')
sheet.paste(im.convert('RGB').resize((W*2,W*2),Image.NEAREST),(0,y+16))
d.rectangle([0,y+16,W*2-1,y+16+W*2-1],outline=(200,200,200))
sheet.save(out)
