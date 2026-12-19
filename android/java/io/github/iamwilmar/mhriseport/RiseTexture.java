package io.github.iamwilmar.mhriseport;

import java.io.*;
import java.nio.*;
import java.nio.channels.FileChannel;
import java.util.Arrays;

// Rise stores one mip table per image. Retile the original pixels, including cubemap faces and LUT depth slices.
final class RiseTexture {
    private static final int HEADER = 40, MAGIC = 0x00584554;
    private static final int CUSTOM_TEXTURE_THRESHOLD = 4096, CUSTOM_TEXTURE_LIMIT = 512;
    // Switch Rise's ResourceManager texture pool rejects single allocations >= 4 MB (0x400000).
    // Keep a 64 KB alignment margin below 4 MB.
    static final long MAX_POOL_TILED_BYTES = 4L * 1024 * 1024 - 65536;
    private static final long AUTO_COMPRESS_RGBA_PIXELS = 256L * 256L;
    private static int u16(ByteBuffer b, int p) {
        return Short.toUnsignedInt(b.getShort(p));
    }
    private static int div(int a, int b) {
        return (a + b - 1) / b;
    }
    private static int logHeight(int rows) {
        return Math.min(4, 32 - Integer.numberOfLeadingZeros(div(rows, 8) - 1));
    }
    private static boolean isUncompressed(int format) {
        return format == 28 || format == 29 || format == 10;
    }
    private static long mipTiledBytes(int w, int y, int depth, int block, int bpp,
            int baseHeight, int depthLog, int tileLog) {
        int rows = div(y, block), width = div(w, block);
        int pitch = Math.multiplyExact(width, bpp);
        int bh = 1 << baseHeight;
        while (bh > 1 && rows <= 4 * bh) bh /= 2;
        int rowGobs = div(pitch, 64), tile = 1 << tileLog;
        if (tile > 1 && width > (64 / bpp) * tile && rows > (1 << baseHeight) * 8)
            rowGobs = div(rowGobs, tile) * tile;
        int bd = 1 << depthLog;
        while (bd > 1 && depth <= bd / 2) bd /= 2;
        long gobs = (long) div(depth, bd) * div(rows, 8 * bh) * rowGobs * bd * bh;
        return gobs * 512L;
    }
    private static long totalTiledBytes(int baseW, int baseH, int depth, int images, int count,
            int block, int bpp, int baseHeight, int depthLog, int tileLog) {
        long sum = 0;
        for (int i = 0; i < count; i++) {
            sum += mipTiledBytes(Math.max(1, baseW >> i), Math.max(1, baseH >> i),
                    Math.max(1, depth >> i), block, bpp, baseHeight, depthLog, tileLog);
        }
        return sum * images;
    }
    private static int firstFittingMip(int width, int height, int levels, int maxWidth, int maxHeight)
            throws IOException {
        for (int mip = 0; mip < levels; mip++) {
            if (Math.max(1, width >> mip) <= maxWidth && Math.max(1, height >> mip) <= maxHeight)
                return mip;
        }
        throw new IOException("No mip fits " + maxWidth + "x" + maxHeight + " in " + width + "x" + height
                + " PC texture; export the texture with a full mip chain");
    }
    private static int mips(ByteBuffer b) throws IOException {
        int n = Byte.toUnsignedInt(b.get(15));
        if (b.getInt(0) != MAGIC || (b.getInt(4) != 28 && !(b.getInt(4) == 30 && u16(b, 12) > 1)) || u16(b, 12) == 0
                || b.get(14) == 0 || u16(b, 8) == 0 || u16(b, 10) == 0 || n == 0 || n % 16 != 0)
            throw new IOException("Unsupported Rise TEX header");
        return n / 16;
    }
    private static int unit(int format) throws IOException {
        switch (format) {
            case 71:
            case 72:
            case 80:
            case 81:
                return 8;
            case 74:
            case 75:
            case 77:
            case 78:
            case 83:
            case 84:
            case 95:
            case 96:
            case 98:
            case 99:
                return 16;
            case 28:
            case 29:
                return 4;
            case 10:
                return 8;
            default:
                throw new IOException("Unsupported PC texture format " + format);
        }
    }
    static void convert(File input, File output, byte[] target, boolean matchTier) throws IOException {
        try (RandomAccessFile in = new RandomAccessFile(input, "r");
                RandomAccessFile out = new RandomAccessFile(output, "rw")) {
            byte[] h = new byte[HEADER];
            in.readFully(h);
            ByteBuffer src = RisePak.le(h);
            int levels = mips(src), w = u16(src, 8), y = u16(src, 10), fmt = src.getInt(16), bpp = unit(fmt);
            if (src.getInt(20) != -1)
                throw new IOException("Expected a linear PC texture");
            int images = Byte.toUnsignedInt(h[14]), depth = u16(src, 12);
            int srcBlock = isUncompressed(fmt) ? 1 : 4;
            int first = 0, count;
            byte[] header = h.clone();
            ByteBuffer result = RisePak.le(header);
            int depthLog = 0, tileLog = 0;
            int targetFmt = -1;
            int targetW = 0, targetH = 0, targetMips = 0;
            if (depth > 1 && target == null) {
                if (w != 32 || y != 32 || depth != 32 || levels != 1 || images != 1)
                    throw new IOException("No matching NS volume texture layout");
                // Rise's 32-cubed color grading LUTs use one GOB in Y and sixteen in Z.
                depthLog = 4;
            }
            if (target != null) {
                ByteBuffer ns = RisePak.le(target);
                targetMips = mips(ns);
                if (ns.getInt(20) != 1 || (ns.get(32) & 15) > 5 || ((ns.get(32) & 255) >> 4) > 5
                        || (ns.get(33) & 255) > 5 || u16(ns, 12) != depth || ns.get(14) != h[14])
                    throw new IOException("Unsupported NS texture layout");
                targetFmt = ns.getInt(16);
                targetW = u16(ns, 8);
                targetH = u16(ns, 10);
                if (matchTier) {
                    while (first < levels
                            && (Math.max(1, w >> first) != targetW || Math.max(1, y >> first) != targetH))
                        first++;
                    if (first + targetMips > levels)
                        throw new IOException("PC mip chain does not cover the NS texture tier");
                } else if (depth == 1) {
                    first = firstFittingMip(w, y, levels, targetW, targetH);
                }
                count = matchTier ? targetMips : levels - first;
                System.arraycopy(target, 24, header, 24, 16);
                depthLog = (target[32] & 255) >> 4;
                tileLog = target[33];
            } else {
                if (depth == 1 && Math.max(w, y) > CUSTOM_TEXTURE_THRESHOLD)
                    first = firstFittingMip(w, y, levels, CUSTOM_TEXTURE_LIMIT, CUSTOM_TEXTURE_LIMIT);
                count = levels - first;
                result.putShort(36, (short) 7);
                result.putShort(38, (short) 1);
            }

            boolean canCompressBc3 = (fmt == 28 || fmt == 29) && depth == 1;
            int initialW = Math.max(1, w >> first), initialH = Math.max(1, y >> first);
            int baseHeight = target != null ? (target[32] & 15)
                    : (depth > 1 ? 0 : logHeight(div(initialH, srcBlock)));
            boolean compressToBc3 = false;
            if (canCompressBc3) {
                boolean targetCompressed = target != null && !isUncompressed(targetFmt);
                long rawTiled = totalTiledBytes(initialW, initialH, depth, images, count,
                        srcBlock, bpp, baseHeight, depthLog, tileLog);
                if ((target == null && (long) initialW * initialH > AUTO_COMPRESS_RGBA_PIXELS)
                        || targetCompressed || rawTiled > MAX_POOL_TILED_BYTES) {
                    compressToBc3 = true;
                }
            }

            int outFmt = compressToBc3 ? (fmt == 28 ? 77 : 78) : fmt;
            int outBlock = compressToBc3 ? 4 : srcBlock;
            int outBpp = compressToBc3 ? 16 : bpp;
            boolean layoutFromTarget = target != null;
            if (compressToBc3 && layoutFromTarget) {
                boolean sameTileUnit = !isUncompressed(targetFmt) && unit(targetFmt) == outBpp;
                if (!sameTileUnit) {
                    layoutFromTarget = false;
                    tileLog = 0;
                }
            }
            if (!layoutFromTarget && depth == 1)
                baseHeight = logHeight(div(initialH, outBlock));

            int outW = initialW, outH = initialH;
            int extraDownscaleShift = 0;
            long outTiled = totalTiledBytes(outW, outH, depth, images, count,
                    outBlock, outBpp, baseHeight, depthLog, tileLog);
            if (outTiled > MAX_POOL_TILED_BYTES && !matchTier && depth == 1) {
                while (outTiled > MAX_POOL_TILED_BYTES && first + 1 < levels) {
                    first++;
                    count = levels - first;
                    outW = Math.max(1, w >> first);
                    outH = Math.max(1, y >> first);
                    tileLog = 0;
                    baseHeight = logHeight(div(outH, outBlock));
                    outTiled = totalTiledBytes(outW, outH, depth, images, count,
                            outBlock, outBpp, baseHeight, depthLog, tileLog);
                }
                if (compressToBc3 && target == null) {
                    while (outTiled > MAX_POOL_TILED_BYTES && (outW > 1 || outH > 1)) {
                        extraDownscaleShift++;
                        outW = Math.max(1, outW >> 1);
                        outH = Math.max(1, outH >> 1);
                        tileLog = 0;
                        baseHeight = logHeight(div(outH, outBlock));
                        outTiled = totalTiledBytes(outW, outH, depth, images, count,
                                outBlock, outBpp, baseHeight, depthLog, tileLog);
                    }
                }
            }
            if (outTiled > MAX_POOL_TILED_BYTES) {
                throw new IOException("Texture exceeds Switch 4 MB pool limit (" + outW + "x" + outH
                        + ", fmt=" + outFmt + ", " + (outTiled / 1024) + " KB tiled); "
                        + "re-export as BC7/BC3 with mipmaps or lower resolution");
            }

            result.putInt(16, outFmt);
            result.putInt(20, 1);
            result.putInt(4, 28);
            header[32] = (byte) (baseHeight | depthLog << 4);
            header[33] = (byte) tileLog;
            result.putShort(8, (short) outW);
            result.putShort(10, (short) outH);
            header[15] = (byte) (16 * count);
            byte[] table = new byte[16 * levels * images];
            in.readFully(table);
            ByteBuffer srcMips = RisePak.le(table);
            byte[] index = new byte[16 * count * images];
            ByteBuffer dstMips = RisePak.le(index);
            out.setLength(0);
            out.write(header);
            out.write(index);
            byte[] gob = new byte[512];
            byte[] batch = new byte[65536];
            for (int image = 0; image < images; image++) {
                for (int i = first; i < first + count; i++) {
                    int srcMipW = Math.max(1, w >> i), srcMipH = Math.max(1, y >> i);
                    int srcRows = div(srcMipH, srcBlock), srcWidth = div(srcMipW, srcBlock);
                    int packedPitch = Math.multiplyExact(srcWidth, bpp);
                    int slices = Math.max(1, depth >> i), record = 16 * (image * levels + i);
                    // PC mips can have D3D12 row padding. Only the source advances by that stride.
                    int srcPitch = srcMips.getInt(record + 8);
                    long srcSliceSize = (long) srcPitch * srcRows, srcSize = srcSliceSize * slices;
                    long offset = srcMips.getLong(record);
                    if (srcPitch < packedPitch || (srcPitch != packedPitch && srcPitch % 256 != 0)
                            || srcSize > Integer.MAX_VALUE
                            || srcMips.getInt(record + 12) != srcSliceSize || offset < HEADER + table.length
                            || offset > in.length() - srcSize)
                        throw new IOException("Invalid PC texture mip " + i + " (" + srcMipW + "x" + srcMipH
                                + ", pitch " + srcPitch + " for rows of " + packedPitch + " bytes)");
                    ByteBuffer rawPixels = in.getChannel().map(FileChannel.MapMode.READ_ONLY, offset, srcSize);
                    ByteBuffer pixels;
                    int rows, width, pitch, readStride;
                    if (compressToBc3) {
                        int mipW = Math.max(1, srcMipW >> extraDownscaleShift);
                        int mipH = Math.max(1, srcMipH >> extraDownscaleShift);
                        byte[] encoded;
                        if (extraDownscaleShift > 0) {
                            byte[] down = downsampleRgba(rawPixels, srcMipW, srcMipH, srcPitch, extraDownscaleShift);
                            encoded = encodeBc3(ByteBuffer.wrap(down), mipW, mipH, mipW * 4);
                        } else {
                            encoded = encodeBc3(rawPixels, mipW, mipH, srcPitch);
                        }
                        rows = div(mipH, outBlock);
                        width = div(mipW, outBlock);
                        pitch = Math.multiplyExact(width, outBpp);
                        readStride = pitch;
                        pixels = ByteBuffer.wrap(encoded);
                    } else {
                        rows = srcRows;
                        width = srcWidth;
                        pitch = packedPitch;
                        readStride = srcPitch;
                        pixels = rawPixels;
                    }
                    int bh = 1 << baseHeight;
                    while (bh > 1 && rows <= 4 * bh) bh /= 2;
                    int rowGobs = div(pitch, 64), tile = 1 << tileLog;
                    if (tile > 1 && width > (64 / outBpp) * tile && rows > (1 << baseHeight) * 8)
                        rowGobs = div(rowGobs, tile) * tile;
                    long start = out.getFilePointer(), tiled = 0, stored = 1;
                    int used = 0;
                    int bd = 1 << depthLog;
                    while (bd > 1 && slices <= bd / 2) bd /= 2;
                    for (int slab = 0; slab < div(slices, bd); slab++)
                        for (int group = 0; group < div(rows, 8 * bh); group++)
                            for (int gx = 0; gx < rowGobs; gx++)
                                for (int dz = 0; dz < bd; dz++)
                                    for (int gy = 0; gy < bh; gy++) {
                                        Arrays.fill(gob, (byte) 0);
                                        // Each GOB is 64 bytes wide by 8 rows, ordered in 16-byte sectors.
                                        for (int s = 0; s < 512; s += 16) {
                                            int x = gx * 64 + ((s >> 8) & 1) * 32 + ((s >> 5) & 1) * 16;
                                            int row = (group * bh + gy) * 8 + ((s >> 6) & 3) * 2 + ((s >> 4) & 1);
                                            int z = slab * bd + dz;
                                            if (z >= slices || row >= rows || x >= pitch)
                                                continue;
                                            pixels.position((z * rows + row) * readStride + x);
                                            pixels.get(gob, s, Math.min(16, pitch - x));
                                        }
                                        for (int j = 511; j >= 0; j--)
                                            if (gob[j] != 0) {
                                                stored = tiled + j + 1;
                                                break;
                                            }
                                        System.arraycopy(gob, 0, batch, used, 512);
                                        used += 512;
                                        tiled += 512;
                                        if (used == batch.length) {
                                            out.write(batch);
                                            used = 0;
                                        }
                                    }
                    if (used != 0)
                        out.write(batch, 0, used);
                    if (tiled > Integer.MAX_VALUE)
                        throw new IOException("Texture mip exceeds TEX.28 size");
                    out.setLength(start + stored);
                    out.seek(start + stored);
                    dstMips.putLong(start).putInt((int) stored).putInt((int) tiled);
                }
            }
            out.seek(HEADER);
            out.write(index);
        }
    }

    private static byte[] downsampleRgba(ByteBuffer src, int w, int h, int stride, int shift) {
        byte[] cur = new byte[Math.multiplyExact(w, Math.multiplyExact(h, 4))];
        for (int row = 0; row < h; row++) {
            src.position(row * stride);
            src.get(cur, row * w * 4, w * 4);
        }
        int cw = w, ch = h;
        for (int step = 0; step < shift; step++) {
            int nw = Math.max(1, cw >> 1), nh = Math.max(1, ch >> 1);
            byte[] next = new byte[nw * nh * 4];
            for (int ny = 0; ny < nh; ny++) {
                int y0 = Math.min(ny * 2, ch - 1), y1 = Math.min(y0 + 1, ch - 1);
                for (int nx = 0; nx < nw; nx++) {
                    int x0 = Math.min(nx * 2, cw - 1), x1 = Math.min(x0 + 1, cw - 1);
                    int p00 = (y0 * cw + x0) * 4, p10 = (y0 * cw + x1) * 4;
                    int p01 = (y1 * cw + x0) * 4, p11 = (y1 * cw + x1) * 4;
                    int dst = (ny * nw + nx) * 4;
                    for (int c = 0; c < 4; c++) {
                        int sum = (cur[p00 + c] & 255) + (cur[p10 + c] & 255)
                                + (cur[p01 + c] & 255) + (cur[p11 + c] & 255);
                        next[dst + c] = (byte) ((sum + 2) >>> 2);
                    }
                }
            }
            cur = next;
            cw = nw;
            ch = nh;
        }
        return cur;
    }

    // Pure-Java BC3 (DXT5) encoder: 8-byte interpolated alpha block + 8-byte 4-color RGB565 block.
    // Preserves 8-bit alpha fidelity (choosing 8-level vs 6-level+0/255 mode per block) and ignores
    // fully transparent pixels when fitting RGB endpoints to prevent dark edge halos on VFX sprites.
    private static byte[] encodeBc3(ByteBuffer rgba, int width, int height, int stride) {
        int blocksW = div(width, 4), blocksH = div(height, 4);
        byte[] out = new byte[Math.multiplyExact(blocksW, Math.multiplyExact(blocksH, 16))];
        int[] br = new int[16], bg = new int[16], bb = new int[16], ba = new int[16];
        int[] palA8 = new int[8], palA6 = new int[8];
        int[] pr = new int[4], pg = new int[4], pb = new int[4];
        int dst = 0;
        for (int by = 0; by < blocksH; by++) {
            int baseY = by * 4;
            for (int bx = 0; bx < blocksW; bx++) {
                int baseX = bx * 4;
                for (int dy = 0; dy < 4; dy++) {
                    int py = Math.min(baseY + dy, height - 1);
                    int rowOff = py * stride;
                    for (int dx = 0; dx < 4; dx++) {
                        int px = Math.min(baseX + dx, width - 1);
                        int p = rowOff + px * 4;
                        int idx = dy * 4 + dx;
                        br[idx] = rgba.get(p) & 255;
                        bg[idx] = rgba.get(p + 1) & 255;
                        bb[idx] = rgba.get(p + 2) & 255;
                        ba[idx] = rgba.get(p + 3) & 255;
                    }
                }
                encodeBc3AlphaBlock(ba, palA8, palA6, out, dst);
                encodeBc3ColorBlock(br, bg, bb, ba, pr, pg, pb, out, dst + 8);
                dst += 16;
            }
        }
        return out;
    }

    private static void encodeBc3AlphaBlock(int[] a, int[] pal8, int[] pal6, byte[] out, int off) {
        int minA = 255, maxA = 0;
        int minInt = 255, maxInt = 0;
        boolean hasZeroOrFull = false, hasInterior = false;
        for (int i = 0; i < 16; i++) {
            int v = a[i];
            if (v < minA) minA = v;
            if (v > maxA) maxA = v;
            if (v == 0 || v == 255) {
                hasZeroOrFull = true;
            } else {
                hasInterior = true;
                if (v < minInt) minInt = v;
                if (v > maxInt) maxInt = v;
            }
        }
        if (minA == maxA) {
            out[off] = (byte) minA;
            out[off + 1] = (byte) minA;
            for (int i = 2; i < 8; i++) out[off + i] = 0;
            return;
        }
        // Mode 1: 8-level interpolation (a0 > a1)
        int a0 = maxA, a1 = minA;
        pal8[0] = a0;
        pal8[1] = a1;
        for (int k = 2; k < 8; k++) pal8[k] = ((8 - k) * a0 + (k - 1) * a1 + 3) / 7;
        long bits8 = 0;
        int err8 = 0;
        for (int i = 0; i < 16; i++) {
            int v = a[i], bestIdx = 0, bestDist = Integer.MAX_VALUE;
            for (int k = 0; k < 8; k++) {
                int d = Math.abs(v - pal8[k]);
                if (d < bestDist) {
                    bestDist = d;
                    bestIdx = k;
                }
            }
            err8 += bestDist * bestDist;
            bits8 |= ((long) bestIdx) << (3 * i);
        }
        int bestA0 = a0, bestA1 = a1;
        long bestBits = bits8;
        // Mode 2: 6-level interpolation + exact 0 & 255 (a0 <= a1)
        if (hasZeroOrFull && hasInterior && err8 > 0) {
            int b0 = minInt, b1 = maxInt;
            pal6[0] = b0;
            pal6[1] = b1;
            for (int k = 2; k < 6; k++) pal6[k] = ((6 - k) * b0 + (k - 1) * b1 + 2) / 5;
            pal6[6] = 0;
            pal6[7] = 255;
            long bits6 = 0;
            int err6 = 0;
            for (int i = 0; i < 16; i++) {
                int v = a[i], bestIdx = 0, bestDist = Integer.MAX_VALUE;
                for (int k = 0; k < 8; k++) {
                    int d = Math.abs(v - pal6[k]);
                    if (d < bestDist) {
                        bestDist = d;
                        bestIdx = k;
                    }
                }
                err6 += bestDist * bestDist;
                bits6 |= ((long) bestIdx) << (3 * i);
            }
            if (err6 < err8) {
                bestA0 = b0;
                bestA1 = b1;
                bestBits = bits6;
            }
        }
        out[off] = (byte) bestA0;
        out[off + 1] = (byte) bestA1;
        for (int b = 0; b < 6; b++) out[off + 2 + b] = (byte) (bestBits >>> (8 * b));
    }

    private static int packRgb565(int r, int g, int b) {
        int r5 = (r * 31 + 127) / 255;
        int g6 = (g * 63 + 127) / 255;
        int b5 = (b * 31 + 127) / 255;
        return (r5 << 11) | (g6 << 5) | b5;
    }

    private static void encodeBc3ColorBlock(int[] r, int[] g, int[] b, int[] a,
            int[] pr, int[] pg, int[] pb, byte[] out, int off) {
        int minR = 255, maxR = 0, minG = 255, maxG = 0, minB = 255, maxB = 0;
        int visCount = 0;
        for (int i = 0; i < 16; i++) {
            if (a[i] == 0) continue;
            visCount++;
            if (r[i] < minR) minR = r[i];
            if (r[i] > maxR) maxR = r[i];
            if (g[i] < minG) minG = g[i];
            if (g[i] > maxG) maxG = g[i];
            if (b[i] < minB) minB = b[i];
            if (b[i] > maxB) maxB = b[i];
        }
        if (visCount == 0) {
            for (int i = 0; i < 16; i++) {
                if (r[i] < minR) minR = r[i];
                if (r[i] > maxR) maxR = r[i];
                if (g[i] < minG) minG = g[i];
                if (g[i] > maxG) maxG = g[i];
                if (b[i] < minB) minB = b[i];
                if (b[i] > maxB) maxB = b[i];
            }
        }
        // Choose principal diagonal of the RGB bounding box using covariance signs against green/dominant axis.
        int dr = maxR - minR, dg = maxG - minG, db = maxB - minB;
        int insetR = dr >> 4, insetG = dg >> 4, insetB = db >> 4;
        int loR = Math.min(255, minR + insetR), hiR = Math.max(0, maxR - insetR);
        int loG = Math.min(255, minG + insetG), hiG = Math.max(0, maxG - insetG);
        int loB = Math.min(255, minB + insetB), hiB = Math.max(0, maxB - insetB);

        int e0r = hiR, e0g = hiG, e0b = hiB;
        int e1r = loR, e1g = loG, e1b = loB;
        if (dr > 0 || dg > 0 || db > 0) {
            int midR = (minR + maxR) >> 1, midG = (minG + maxG) >> 1, midB = (minB + maxB) >> 1;
            long covRG = 0, covRB = 0, covGB = 0;
            for (int i = 0; i < 16; i++) {
                if (visCount > 0 && a[i] == 0) continue;
                int cr = r[i] - midR, cg = g[i] - midG, cb = b[i] - midB;
                covRG += (long) cr * cg;
                covRB += (long) cr * cb;
                covGB += (long) cg * cb;
            }
            if (dg >= dr && dg >= db) {
                if (covRG < 0) { e0r = loR; e1r = hiR; }
                if (covGB < 0) { e0b = loB; e1b = hiB; }
            } else if (dr >= dg && dr >= db) {
                if (covRG < 0) { e0g = loG; e1g = hiG; }
                if (covRB < 0) { e0b = loB; e1b = hiB; }
            } else {
                if (covRB < 0) { e0r = loR; e1r = hiR; }
                if (covGB < 0) { e0g = loG; e1g = hiG; }
            }
        }

        int c0 = packRgb565(e0r, e0g, e0b);
        int c1 = packRgb565(e1r, e1g, e1b);
        if (c0 < c1) {
            int tmp = c0;
            c0 = c1;
            c1 = tmp;
        }
        out[off] = (byte) (c0 & 255);
        out[off + 1] = (byte) ((c0 >>> 8) & 255);
        out[off + 2] = (byte) (c1 & 255);
        out[off + 3] = (byte) ((c1 >>> 8) & 255);
        if (c0 == c1) {
            out[off + 4] = out[off + 5] = out[off + 6] = out[off + 7] = 0;
            return;
        }
        int r0 = (c0 >>> 11) & 31, g0 = (c0 >>> 5) & 63, b0 = c0 & 31;
        int r1 = (c1 >>> 11) & 31, g1 = (c1 >>> 5) & 63, b1 = c1 & 31;
        pr[0] = (r0 << 3) | (r0 >>> 2);
        pg[0] = (g0 << 2) | (g0 >>> 4);
        pb[0] = (b0 << 3) | (b0 >>> 2);
        pr[1] = (r1 << 3) | (r1 >>> 2);
        pg[1] = (g1 << 2) | (g1 >>> 4);
        pb[1] = (b1 << 3) | (b1 >>> 2);
        pr[2] = (2 * pr[0] + pr[1] + 1) / 3;
        pg[2] = (2 * pg[0] + pg[1] + 1) / 3;
        pb[2] = (2 * pb[0] + pb[1] + 1) / 3;
        pr[3] = (pr[0] + 2 * pr[1] + 1) / 3;
        pg[3] = (pg[0] + 2 * pg[1] + 1) / 3;
        pb[3] = (pb[0] + 2 * pb[1] + 1) / 3;

        int bits = 0;
        for (int i = 0; i < 16; i++) {
            int bestIdx = 0, bestDist = Integer.MAX_VALUE;
            int rv = r[i], gv = g[i], bv = b[i];
            for (int k = 0; k < 4; k++) {
                int er = rv - pr[k], eg = gv - pg[k], eb = bv - pb[k];
                int d = er * er + eg * eg + eb * eb;
                if (d < bestDist) {
                    bestDist = d;
                    bestIdx = k;
                }
            }
            bits |= bestIdx << (2 * i);
        }
        out[off + 4] = (byte) (bits & 255);
        out[off + 5] = (byte) ((bits >>> 8) & 255);
        out[off + 6] = (byte) ((bits >>> 16) & 255);
        out[off + 7] = (byte) ((bits >>> 24) & 255);
    }
}
