#!/usr/bin/env python3
"""Render the two Afterglow desktop prints. Offline artwork tool, not a build step.

Run from the Lumen root with NumPy and Pillow. Coordinates are in a 1600 × 1000
design space. All of the art, including the reflections, comes from these curves.
"""
from pathlib import Path

import numpy as np
from PIL import Image


def rgb(code):
    return np.array(list(bytes.fromhex(code)), dtype=float)


def smooth(v):
    t = np.clip(v, 0, 1)
    return t * t * (3 - 2 * t)


def blend(a, b, weight):
    return a + (b - a) * np.asarray(weight)[..., None]


def gradient(v, stops):
    positions, colors = zip(*stops)
    return np.stack([np.interp(v, positions, channel)
                     for channel in np.array([rgb(c) for c in colors]).T], axis=-1)


def wave(x, phase):
    return (np.sin(x * .007 + phase) + .36 * np.sin(x * .012 + phase * 2)
            + .08 * np.sin(x * .027 - phase))


def render(day):
    rng = np.random.default_rng(227)
    w, h = 1920, 1200
    x, y = (np.arange(w)[None, :] + .5) * 1600/w, (np.arange(h)[:, None] + .5) * 1000/h
    horizon = 704
    sun = 1108

    def color(dark, light):
        return rgb(light if day else dark)

    # An off-centre light source. Cool the edges while leaving the valley open.
    sky = gradient(y, ([(0, "527aca"), (300, "92c3ef"), (490, "ffd8c8"), (710, "fff1c5")]
                       if day else
                       [(0, "0a1036"), (280, "192867"), (480, "66529c"),
                        (620, "e98da4"), (710, "ffcca4")]))
    sky = blend(sky, color("0d1349", "4883d0"),
                .72 * smooth(np.abs(x-sun)/950) * smooth((y+160)/820))
    distance = np.hypot(x - sun, y - 505)
    sky = blend(sky, color("ffbc9d", "ffefcb"), .86*np.exp(-distance**2/112000))
    sky = blend(sky, color("ffe5bd", "fffcdc"), .92*np.exp(-distance/145))
    if not day:
        for sx, sy, strength in rng.uniform(size=(290, 3)):
            i, j = int(sx*(w-6))+3, int(sy*(h*.46))+3
            d2 = (x[:, i-3:i+4]-x[0, i])**2 + (y[j-3:j+4]-y[j, 0])**2
            sky[j-3:j+4, i-3:i+4] += (145*strength**3*(1-sy)*np.exp(-d2/.7))[..., None]

    # Folded ribbons of light. Each has a sharp leading edge and a broad tail.
    for n, (offset, opacity) in enumerate(((0, .25), (72, .47), (95, .26), (146, .10))):
        v = (y - (322 + offset - .41*x + 146*np.sin(.0036*x - 1.16 + n*.12)
                  + 31*np.sin(.0078*x + .15*n)))
        band = np.exp(-np.abs(v)/(70+n*12)) * smooth((v+3)/8) * smooth((1560-x)/600)
        sky = blend(sky, color("56d9fd", "dcfbff"), opacity * band)
        sky += (np.exp(-np.abs(v)/2.5) * .44 * opacity * smooth((1500-x)/760))[..., None] * 168
        if n == 1:
            fluting = np.cos((v + 1.5*np.sin(x*.012))*1.4) + .33*np.cos(v*.28)
            sky += (fluting*band*6*smooth((1300-x)/440))[...,None]
    for i, (offset, width) in enumerate(((0, 80), (138, 19), (170, 7))):
        v = y - (84 + (x-1280)**2 * .00055 + offset + 28*np.sin(.006*x))
        sky = blend(sky, color("c4a1ff", "fff3da"),
                    smooth((x-660)/810)*np.exp(-np.abs(v)/width)*.22)

    # Sun, halo and the fine high cloud stretching across it.
    sky += np.exp(-abs(distance-105)/26)[..., None] * color("302521", "211709")
    sky = blend(sky, color("fff6df", "fffdf0"), smooth((88-distance)*1.2))
    for i in range(8):
        u = 90 * i + 135
        v = y - (376+24*i+.035*(x-u)+9*wave(x,i))
        cloud = np.exp(-((x-u)/(300+i*25))**2 - np.abs(v)/3)
        sky = blend(sky, color("ffccdd", "ffffff"), cloud * .14)

    # Overlapping silhouettes with a thin sunlit fold on the near face.
    ridges = [
        ([395, 446, 492, 377, 441, 528, 501, 565, 516, 602, 569, 630, 581, 542, 442, 502, 395],
         "7862b4", "f28b9e", "8b9be0", "ffceba"),
        ([410, 451, 386, 455, 545, 566, 532, 611, 596, 624, 645, 656, 602, 556, 592, 510, 470],
         "564fbb", "db83bc", "8179c9", "e4b0cd"),
        ([443, 521, 505, 547, 553, 612, 644, 625, 654, 668, 682, 686, 654, 630, 585, 570, 498],
         "393b9d", "926bc7", "556ac2", "baa5ef"),
        ([465, 510, 572, 605, 625, 671, 657, 686, 696, 701, 700, 698, 694, 650, 623, 579, 566],
         "181e68", "6250af", "344f9e", "8e90db"),
    ]
    for i, (points, a, b, c, d) in enumerate(ridges):
        xx = np.arange(len(points))*100
        # Subdivide each cut; carry the profile sideways as it falls into shade.
        spine = np.interp(x, xx, points) + (11-i*2)*wave(x*2.3, i+1)
        ridge = spine.copy()
        for k in (32, 16, 8, 4, 2):
            knots = np.arange(0,1601,k)
            ridge += np.interp(x, knots, rng.normal(size=len(knots))) * k**.68 * .7
        v = y-ridge
        fog = np.exp(-((x-sun)/510)**2) * .86 + .12
        base = blend(color(a,c), color(b,d), fog)
        side = np.interp(x, xx, np.gradient(points))
        face = blend(base, color("ffc3b8", "ffe5cc"),
                     .38*smooth((42-v)/58)*smooth((side+20)/76)*fog)
        slope = np.interp(x + .48*np.maximum(v,0)*np.sign(sun-x),x[0],np.gradient(ridge[0]))
        ice = smooth((slope*np.sign(sun-x)+.36)/1.5)*np.exp(-np.abs(v)/23)
        face = blend(face, color("ffcdaf", "fff3e1"), ice*(1-i/5)*(.3+.6*fog))
        face += (slope * .5 * np.exp(-np.abs(v)/48))[...,None]*10
        face += np.exp(-np.abs(v)/2.2)[...,None]*color("291827", "24221c")
        face = blend(face, color("1a295e", "254b92"), .57*smooth(v/196))
        sky = blend(sky, face, smooth(v+.5))

    # Still water, with narrow horizontal displacements in the reflection.
    lake = y[:, 0] > horizon
    depth = (y[lake]-horizon)/(1000-horizon)
    ripple = rng.normal(size=depth.shape) * (1+depth*5)
    ripple = ripple + (1+depth*1.8)*np.sin(x*.07+y[lake]*.75+np.sin(x*.08))
    ix = np.clip((x*w/1600 + ripple*3).astype(int),0,w-1)
    iy = np.clip(((horizon-depth*335+ripple)*h/1000).astype(int),0,h-1)
    water = blend(sky[iy,ix], color("0b123e", "32437c"), .18+.76*depth)
    glare = np.exp(-((x-sun-ripple*5)/(70+depth*95))**2)
    water = blend(water, color("ff9c79", "fff4b8"), glare * (.70-.25*depth))
    water += (glare*np.exp(-depth*4)*rng.uniform(-15, 42, size=depth.shape))[..., None]
    sky[lake] = water

    # Dark paper-cut headlands, reflected softly in the lake.
    for i, direction in enumerate((1, -1, 1, -1)):
        u = x if direction == 1 else 1600-x
        reach = (939, 463, 702, 318)[i]
        z = np.maximum(0, 1-u/reach)
        shore = 719 + i*42 + z*(4*wave(u*2.5,i) + 1.3*wave(u*12,i))
        rise = z**.95 * (164+48*wave(u*1.56, i+3)+20*wave(u*4.1, i+9))
        rise += 2.9*z**.7*wave(u*7, i)
        # Distant pine silhouettes: an irregular sawtooth profile, not a texture overlay.
        for j in range(2):
            step = 5+i*2
            roots = np.arange(-step,1600+step,step)
            height = rng.uniform(3,12+i*6,len(roots))
            trees = (1-abs((u/step + .35*j) % 1 - .5)*2)**1.5
            rise += trees*np.interp(u,roots,height)*z**.45
        v = y - shore + rise
        tone = blend(color("282976", "354a96"), color("080e2c", "141f56"), i/3)
        land = blend(tone, color("424bb3", "8596e0"), .41*smooth(u/reach))
        # A continuous silhouette across the shoreline. Two independent
        # cutouts would leave a bright one-pixel gap between land and lake.
        texture = rng.normal(size=(h,1))
        below = np.maximum(y-shore,0)
        reflected = smooth(below/10)
        edge = rise - below*1.2 + reflected*texture*3
        coverage = smooth(v+.5) * smooth((edge+2)/5) * smooth((reach-u+2)/4)
        reflection = blend(land, tone, reflected*.68)
        sky = blend(sky, reflection, coverage*(1-.29*smooth(below/56)))
        sky += (coverage*np.exp(-abs(v)/13)*z**.3)[...,None]*color("0a0d1c", "14111e")
    sky = blend(sky, color("060b22", "121836"), .66*smooth((y-775)/230))
    # Very fine dither keeps the sky smooth on an 8-bit display.
    sky += rng.uniform(-.42,.42,(h,w,1))
    name = "dawn.png" if day else "afterglow.png"
    # Supersample the ridges. Keep a single framebuffer's worth of decoded
    # pixels per print on the default display, including on the login screen.
    image = Image.fromarray(np.clip(sky+.5,0,255).astype("uint8"))
    image.resize((1280, 800), Image.Resampling.LANCZOS).save(Path("assets") / name)


if __name__ == "__main__":
    render(False)
    render(True)
