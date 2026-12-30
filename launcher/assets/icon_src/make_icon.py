"""Draws launcher/assets/MarkOfKri.ico: "MoK" as carved blue metal over slate mist, in the mood of the game's title
screen. The letters are those of the free font Shojumaru, not of the game's logo; nothing here is from the game's files. Needs numpy and Pillow:
    python make_icon.py [preview.png]"""
import os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
N = 1024


def blur(a, sigma):
    r = int(3 * sigma) + 1
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    k /= k.sum()
    size = N + 2 * r
    f = np.fft.rfft(k, size)
    for axis in (0, 1):
        a = np.pad(a, [(r, r) if i == axis else (0, 0) for i in (0, 1)], mode='edge')
        a = np.fft.irfft(np.fft.rfft(a, size, axis=axis) * (f[:, None] if axis == 0 else f), size, axis=axis)
        a = np.take(a, np.arange(2 * r, 2 * r + N), axis=axis)
    return a


def distance(mask, reach=90):
    """How far each pixel of the mask is from its outside, up to `reach`."""
    col = np.where(mask, float(reach), 0.0)
    for y in range(1, N):
        col[y] = np.minimum(col[y], col[y - 1] + 1)
    for y in range(N - 2, -1, -1):
        col[y] = np.minimum(col[y], col[y + 1] + 1)
    sq = np.pad(col ** 2, ((0, 0), (reach, reach)), constant_values=reach ** 2)
    out = np.full((N, N), float(reach ** 2))
    for dx in range(-reach, reach + 1):
        np.minimum(out, sq[:, reach + dx:reach + dx + N] + dx * dx, out=out)
    return np.sqrt(out)


def shape(small):
    """The letters M o K, as separate parts so that each gets a ridge of its own. Font: Shojumaru (SIL OFL 1.1)."""
    path = os.path.join(HERE, '..', 'Shojumaru-Regular.ttf')
    margin = 26 if small else 84
    parts, x, boxes = [], 0.0, []
    for text, size in (('M', 1.0), ('o', 0.74), ('K', 1.0)):  # drawn large, then fitted into the tile together
        font = ImageFont.truetype(path, int(900 * size))
        im = Image.new('L', (2200, 1600), 0)
        ImageDraw.Draw(im).text((400, 200), text, font=font, fill=255)
        im = im.crop(im.getbbox())
        boxes.append((im, x))
        x += im.width + (34 if small else 22)
    total, height = x - (34 if small else 22), max(im.height for im, _ in boxes)
    sx = (N - 2 * margin) / total
    sy = min(sx * (1.75 if small else 1.45), (N - 2 * margin) / height)  # the letters stand tall, as on the title screen
    base = N / 2 + height * sy / 2
    for i, (im, at) in enumerate(boxes):
        im = im.resize((round(im.width * sx), round(im.height * sy)), Image.LANCZOS)
        if small:
            im = im.filter(ImageFilter.MaxFilter(9))
        page = Image.new('L', (N, N), 0)
        page.paste(im, (round(margin + at * sx), round(base - im.height - (0 if i != 1 else height * sy * 0.06))))
        parts.append(np.array(page) > 127)
    return parts


def mist(seed=11):
    r = np.random.default_rng(seed)
    out = np.zeros((N, N))
    for cells, amount in ((3, 1.0), (6, 0.55), (13, 0.25)):
        g = r.random((cells, cells + 2))
        out += amount * np.array(Image.fromarray((g * 255).astype('uint8')).resize((N, N), Image.BICUBIC), float) / 255
    return (out - out.min()) / (out.max() - out.min())


def ramp(v, stops):
    xs = [s[0] for s in stops]
    return np.stack([np.interp(v, xs, [s[1][c] for s in stops]) for c in range(3)], -1)


def draw(small=False):
    yy, xx = np.mgrid[0:N, 0:N] / N
    parts = shape(small)
    allofit = np.any(parts, 0)
    # tile
    tile = Image.new('L', (N, N), 0)
    ImageDraw.Draw(tile).rounded_rectangle([16, 16, N - 16, N - 16], 190, fill=255)
    tile = np.array(tile.filter(ImageFilter.GaussianBlur(1.2)), float) / 255
    fog = ramp(np.clip(mist() * 0.95 + 0.12 - 0.55 * np.hypot(xx - 0.5, yy - 0.5), 0, 1), [(0, (15, 15, 28)), (0.45, (46, 47, 70)), (1, (112, 115, 156))])
    glow = blur(allofit.astype(float), 46)
    rgb = fog + glow[..., None] * np.array([18, 62, 120]) * 1.1
    inside = distance(tile > 0.5)
    rgb *= (0.45 + 0.55 * np.clip(inside / 60, 0, 1))[..., None]
    rim = np.exp(-((inside - 13) / 6.0) ** 2)
    rgb += rim[..., None] * ramp(1 - yy, [(0, (18, 44, 120)), (1, (92, 170, 214))]) * 0.75
    # shadow, dark edge, then the carved metal of each part
    shadow = blur(np.roll(allofit, (16, 10), (0, 1)).astype(float), 14)
    rgb *= (1 - 0.7 * shadow)[..., None]
    far = distance(~allofit)
    edge = np.clip(((30 if small else 17) - far) / 2.5, 0, 1)[..., None]
    rgb = rgb * (1 - edge) + np.array([13, 11, 40]) * edge
    light = np.array([-0.45, -0.72, 0.53]); light /= np.linalg.norm(light)
    for p in parts:
        gap = np.clip((9 - distance(~p)) / 2, 0, 1)[..., None] * (0.0 if small else 1.0)
        rgb = rgb * (1 - gap) + np.array([13, 11, 40]) * gap
        depth = blur(distance(p), 4.0)
        gy, gx = np.gradient(depth)
        n = np.stack([-gx * 1.15, -gy * 1.15, np.ones_like(gx)], -1)
        n /= np.linalg.norm(n, axis=-1, keepdims=True)
        lit = np.clip(n @ light, 0, 1)
        v = np.clip((0.2 if small else 0.1) + 0.78 * lit ** 1.2 + 0.24 * (0.6 - yy) + 0.10 * (mist(5) - 0.5), 0, 1)
        metal = ramp(v, [(0, (14, 20, 92)), (0.3, (24, 58, 168)), (0.58, (34, 124, 200)), (0.8, (96, 204, 230)), (1, (226, 250, 255))])
        cover = np.clip(blur(p.astype(float), 1.0), 0, 1)[..., None]
        rgb = rgb * (1 - cover) + metal * cover
    a = np.dstack([np.clip(rgb, 0, 255), tile * 255]).astype('uint8')
    return Image.fromarray(a, 'RGBA')


big, little = draw(), draw(True)
sizes = [256, 128, 64, 48, 40, 32, 24, 20, 16]
frames = [(big if s >= 96 else little).resize((s, s), Image.LANCZOS) for s in sizes]
frames[0].save(os.path.join(HERE, '..', 'MarkOfKri.ico'), sizes=[(s, s) for s in sizes], append_images=frames[1:])
if len(sys.argv) > 1:
    sheet = Image.new('RGB', (1300, 540), (43, 43, 61))
    ImageDraw.Draw(sheet).rectangle([900, 0, 1300, 540], fill=(235, 238, 243))
    b = big.resize((512, 512), Image.LANCZOS)
    sheet.paste(b, (14, 14), b)
    for ox in (540, 915):
        sheet.paste(frames[0].resize((200, 200), Image.LANCZOS), (ox, 14), frames[0].resize((200, 200), Image.LANCZOS))
        sheet.paste(frames[1], (ox + 215, 14), frames[1])
        x = ox
        for f in frames[2:]:
            sheet.paste(f, (x, 230), f)
            x += f.width + 8
        x = ox
        for f in (frames[5], frames[8]):
            z = f.resize((f.width * 5, f.height * 5), Image.NEAREST)
            sheet.paste(z, (x, 330), z)
            x += z.width + 20
    sheet.save(sys.argv[1])
