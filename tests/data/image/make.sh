#!/bin/sh
# Regenerates the image decoding and thumbnail fixtures (ROADMAP 5.1, 5.2, 5.4) with ImageMagick 7, exiftool and
# libheif's heif-enc (its x265 and aom encoders).
# blocks.*: 48x32, six 16x16 blocks:
#   red    green  blue
#   white* black  yellow      (* half transparent where the format has alpha)
set -e
cd "$(dirname "$0")"
magick -size 16x16 xc:red xc:lime xc:blue +append \
    \( -size 16x16 'xc:rgba(255,255,255,0.5)' xc:black xc:yellow +append \) -append \
    -define png:color-type=6 -define png:exclude-chunks=date,time PNG32:blocks.png
magick blocks.png -background white -alpha remove -alpha off opaque.ppm
magick opaque.ppm -quality 95 -sampling-factor 4:4:4 -strip blocks.jpg
cp blocks.jpg blocks-orient6.jpg
exiftool -q -overwrite_original -n -Orientation=6 blocks-orient6.jpg
magick opaque.ppm blocks.gif
magick blocks.png -define webp:lossless=true blocks.webp
magick blocks.png \( -size 48x32 xc:red \) -loop 0 -define webp:lossless=true \
    blocks-anim.webp
magick blocks.png -quality 100 blocks.jxl
head -c "$(($(stat -c %s blocks.jpg) / 2))" blocks.jpg > truncated.jpg
# 480x320 (the blocks, ten times larger) carrying a 192x128 copy as its EXIF thumbnail,
# orientation 6.
magick opaque.ppm -scale 1000% -quality 90 -sampling-factor 4:4:4 -strip with-thumbnail.jpg
magick opaque.ppm -scale 400% -quality 90 -sampling-factor 4:4:4 -strip thumbnail.jpg
exiftool -q -overwrite_original -n '-ThumbnailImage<=thumbnail.jpg' -Orientation=6 \
    with-thumbnail.jpg
rm thumbnail.jpg
# 96x64, uncompressed 8-bit RGB in strips of 7 rows (the last one short), marked as a
# reduced-resolution image: exiv2 lists such an IFD0 as a TIFF preview, as in Hasselblad's 3FR.
magick opaque.ppm -scale 200% -depth 8 -compress none -define tiff:rows-per-strip=7 \
    tiff-preview.tif
exiftool -q -overwrite_original -n -SubfileType=1 tiff-preview.tif
# 48x32 with the shot written in EXIF (an OM-1's values) and a darktable-like sidecar rated 3.
cp blocks.jpg shot.jpg
exiftool -q -overwrite_original -Make='OM Digital Solutions' -Model=OM-1 \
    -LensModel='OLYMPUS M.12-100mm F4.0' -ExposureTime=1/2000 -FNumber=5.6 -ISO=200 \
    -FocalLength=25 -DateTimeOriginal='2026:08:31 16:34:10' -Orientation#=6 shot.jpg
rm -f shot.jpg.xmp
exiftool -q -o shot.jpg.xmp -XMP-xmp:Rating=3 shot.jpg
# A flat colour with a Display P3 profile (its primaries, sRGB's curve): sRGB's own red.
python3 - <<'PY'
import struct
def fixed(*values):
    return b"".join(struct.pack(">i", round(v * 65536)) for v in values)
curve = b"para\0\0\0\0" + struct.pack(">HH", 3, 0) + fixed(2.4, 1 / 1.055, 0.055 / 1.055, 1 / 12.92, 0.04045)
xyz = lambda *v: b"XYZ \0\0\0\0" + fixed(*v)
tags = {b"wtpt": xyz(0.9642, 1, 0.8249), b"rXYZ": xyz(0.51512, 0.2412, -0.00105),
        b"gXYZ": xyz(0.29198, 0.69225, 0.04189), b"bXYZ": xyz(0.1571, 0.06657, 0.78407),
        b"rTRC": curve, b"gTRC": curve, b"bTRC": curve}
at, table, data = 132 + 12 * len(tags), b"", b""
for name, value in tags.items():
    table += name + struct.pack(">II", at + len(data), len(value))
    data += value
head = struct.pack(">I4xI", at + len(data), 0x04000000) + b"mntrRGB XYZ " + bytes(12) + b"acsp"
head = head.ljust(68, b"\0") + fixed(0.9642, 1, 0.8249)
open("p3.icc", "wb").write(head.ljust(128, b"\0") + struct.pack(">I", len(tags)) + table + data)
PY
magick -size 32x32 "xc:rgb(234,51,35)" -depth 8 -define png:exclude-chunks=date,time \
    -profile p3.icc PNG24:p3.png
for name in p3.jpg p3.webp p3.jxl p3.tif; do
    magick p3.png -quality 100 -define webp:lossless=true $name
done
# The same with an EXIF thumbnail, which has no profile of its own.
magick p3.png -scale 1000% -quality 90 p3-thumbnail.jpg
magick p3.png -scale 500% -quality 90 -strip thumbnail.jpg
exiftool -q -overwrite_original '-ThumbnailImage<=thumbnail.jpg' p3-thumbnail.jpg
rm thumbnail.jpg
heif-enc -q 95 -p chroma=444 -A p3.png -o p3.avif
# 64x64 with a 16x16 preview: the profile on the photo only, an nclx (sRGB's curve) on both.
magick p3.png -scale 200% PNG24:large.png
heif-enc -q 95 -p chroma=444 -A -t 16 --enable-two-colr-boxes --colour_primaries 12 \
    --transfer_characteristic 13 large.png -o p3-preview.avif
rm large.png
rm opaque.ppm
# The blocks as AVIF, shot.jpg as HEIC (turned by the file's own rotation, its EXIF still saying
# orientation 6 too), and 128x64 in a grid of two 64x64 tiles, as phones store their photos.
heif-enc -q 95 -p chroma=444 -A blocks.png -o blocks.avif
heif-enc -q 95 -p chroma=444 shot.jpg -o shot.heic
magick -size 64x64 xc:red xc:blue +append grid.png
heif-enc -q 95 --cut-tiles 64 grid.png -o grid.heic
# The blocks with their colours multiplied by the alpha, and the file saying so.
magick blocks.png -channel RGB -fx 'u*u.a' +channel PNG32:premultiplied.png
heif-enc -q 95 -p chroma=444 -A --premultiplied-alpha premultiplied.png -o premultiplied.avif
# A red square with a thumbnail, a second image; and in a codec Nordend does not read.
magick -size 64x64 xc:red red.png
heif-enc -q 95 -A -t 16 red.png -o with-thumbnail.avif
# Red above blue with a thumbnail, both turned upside down by the file; and a half transparent red
# multiplied by its alpha, with a thumbnail that does not say so.
magick -size 64x32 xc:red xc:blue -append halves.png
heif-enc -q 95 -A -t 16 --rotate-cw 180 halves.png -o turned-thumbnail.avif
magick -size 64x64 'xc:rgba(128,0,0,0.502)' PNG32:halves.png
heif-enc -q 95 -A -t 16 --premultiplied-alpha halves.png -o premultiplied-thumbnail.avif
rm halves.png
heif-enc -q 95 --jpeg2000 red.png -o jpeg2000.heif
rm grid.png premultiplied.png red.png
for name in blocks.avif shot.heic; do
    head -c "$(($(stat -c %s "$name") / 2))" "$name" > "truncated.${name##*.}"
done
