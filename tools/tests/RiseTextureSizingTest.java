package io.github.iamwilmar.mhriseport;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.util.Arrays;

public final class RiseTextureSizingTest {
    // One row of BC7 blocks per face and mip, with distinct data to detect incorrect table indexing.
    private static byte[] texture(int width, int levels, int faces, int sourceMip) {
        int bytes = 40 + 16 * levels * faces;
        for (int i = 0; i < levels; i++)
            bytes += faces * pitch(width, i);
        ByteBuffer b = RisePak.le(new byte[bytes]);
        b.putInt(0x00584554).putInt(28).putShort((short) width).putShort((short) 1).putShort((short) 1);
        b.put((byte) faces).put((byte) (16 * levels)).putInt(98).putInt(-1);
        int offset = 40 + 16 * levels * faces;
        b.position(40);
        for (int face = 0; face < faces; face++) {
            for (int i = 0; i < levels; i++) {
                int size = pitch(width, i);
                b.putLong(offset).putInt(size).putInt(size);
                Arrays.fill(b.array(), offset, offset + size, (byte) (1 + 16 * face + sourceMip + i));
                offset += size;
            }
        }
        return b.array();
    }
    private static int pitch(int width, int mip) {
        return 16 * ((Math.max(1, width >> mip) + 3) / 4);
    }
    private static byte[] convert(File dir, byte[] source, byte[] target, boolean tier) throws IOException {
        File input = File.createTempFile("tex-", ".bin", dir), output = new File(dir, "output");
        Files.write(input.toPath(), source);
        RiseTexture.convert(input, output, target, tier);
        return Files.readAllBytes(output.toPath());
    }
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }
    private static byte[] padded(byte[] packed, int alignment) {
        ByteBuffer src = RisePak.le(packed);
        int levels = Byte.toUnsignedInt(src.get(15)) / 16;
        int bytes = 40 + levels * 16;
        for (int i = 0; i < levels; i++) {
            int pitch = src.getInt(48 + i * 16), rows = src.getInt(52 + i * 16) / pitch;
            bytes += ((pitch + alignment - 1) / alignment) * alignment * rows;
        }
        int offset = 40 + levels * 16;
        byte[] result = Arrays.copyOf(packed, bytes);
        Arrays.fill(result, offset, bytes, (byte) 0xa5);
        ByteBuffer dst = RisePak.le(result);
        for (int i = 0; i < levels; i++) {
            int record = 40 + i * 16, pitch = src.getInt(record + 8), rows = src.getInt(record + 12) / pitch;
            int stride = ((pitch + alignment - 1) / alignment) * alignment;
            dst.putLong(record, offset).putInt(record + 8, stride).putInt(record + 12, rows * stride);
            for (int row = 0; row < rows; row++) {
                System.arraycopy(packed, (int) src.getLong(record) + row * pitch, result, offset, pitch);
                offset += stride;
            }
        }
        return result;
    }
    private static void checkPadded(File dir, byte[] packed) throws IOException {
        check(Arrays.equals(convert(dir, packed, null, false), convert(dir, padded(packed, 256), null, false)));
    }
    private static void rejectMip(File dir, byte[] data) throws IOException {
        try {
            convert(dir, data, null, false);
            throw new AssertionError("Invalid mip layout accepted");
        } catch (IOException expected) {
            check(expected.getMessage().contains("Invalid PC texture mip"));
        }
    }
    public static void main(String[] args) throws IOException {
        File dir = Files.createTempDirectory(new File(args[0]).toPath(), "tex-sizing-").toFile();
        byte[] bc = bc7Texture(32, 17, 3, 98);
        checkPadded(dir, bc);
        checkPadded(dir, rgbaTexture(33, 17, 3, 28));
        checkPadded(dir, rgbaTexture(269, 259, 2, 29));
        checkPadded(dir, rgbaTexture(2047, 2048, 1, 29));
        rejectMip(dir, padded(rgbaTexture(17, 11, 1, 28), 128));
        byte[] truncated = padded(bc, 256);
        rejectMip(dir, Arrays.copyOf(truncated, truncated.length - 1));
        RisePak.le(truncated).putInt(52, 128 * 5);
        rejectMip(dir, truncated);
        byte[] full = texture(6144, 13, 6, 0);
        byte[] custom = convert(dir, full, null, false);
        check(Arrays.equals(custom, convert(dir, texture(384, 9, 6, 4), null, false)));
        check(RisePak.le(convert(dir, texture(4096, 1, 1, 0), null, false)).getShort(8) == 4096);

        byte[] nativeHeader = convert(dir, texture(1536, 3, 6, 0), null, false);
        byte[] nativeSize = convert(dir, full, nativeHeader, false);
        check(Arrays.equals(nativeSize, convert(dir, texture(1536, 11, 6, 2), nativeHeader, false)));
        check(Arrays.equals(convert(dir, full, nativeHeader, true),
                convert(dir, texture(1536, 3, 6, 2), nativeHeader, true)));
        check(RisePak.le(convert(dir, texture(192, 3, 6, 0), nativeHeader, false)).getShort(8) == 192);
        try {
            convert(dir, texture(6144, 4, 1, 0), null, false);
            throw new AssertionError("Imported oversized texture without a fitting mip");
        } catch (IOException expected) {
            check(expected.getMessage().contains("512x512"));
        }

        // Uncompressed RGBA8 > 256x256 auto-compresses to BC3 (fmt 29 -> 78, fmt 28 -> 77) under 4 MB.
        byte[] rgba1024 = rgbaTexture(1024, 1024, 2, 29);
        byte[] bc3Out = convert(dir, rgba1024, null, false);
        ByteBuffer bc3Hdr = RisePak.le(bc3Out);
        check(bc3Hdr.getInt(16) == 78);
        check(bc3Hdr.getInt(20) == 1);
        check(bc3Hdr.getShort(8) == 1024 && bc3Hdr.getShort(10) == 1024);
        check(Byte.toUnsignedInt(bc3Hdr.get(15)) == 32);
        check(bc3Hdr.getInt(40 + 12) + bc3Hdr.getInt(56 + 12) <= RiseTexture.MAX_POOL_TILED_BYTES);

        byte[] rgbaUnorm = rgbaTexture(512, 512, 1, 28);
        ByteBuffer bc3UnormHdr = RisePak.le(convert(dir, rgbaUnorm, null, false));
        check(bc3UnormHdr.getInt(16) == 77);
        check(bc3UnormHdr.getShort(8) == 512 && bc3UnormHdr.getShort(10) == 512);

        // Single-mip 2048x2048 RGBA8 (16 MB raw, 4 MB even in BC3) auto-downscales 2x2 to 1024x1024 BC3.
        byte[] rgba2048Single = rgbaTexture(2048, 2048, 1, 29);
        ByteBuffer downHdr = RisePak.le(convert(dir, rgba2048Single, null, false));
        check(downHdr.getInt(16) == 78);
        check(downHdr.getShort(8) == 1024 && downHdr.getShort(10) == 1024);
        check(downHdr.getInt(40 + 12) <= RiseTexture.MAX_POOL_TILED_BYTES);

        // Small RGBA8 (<= 256x256) stays uncompressed.
        ByteBuffer smallHdr = RisePak.le(convert(dir, rgbaTexture(64, 64, 1, 29), null, false));
        check(smallHdr.getInt(16) == 29);

        // Oversized 2048x2048 BC7 with mips drops mip 0 to fit under 4 MB pool cap.
        byte[] bc7Large = bc7Texture(2048, 2048, 3, 99);
        ByteBuffer bc7DropHdr = RisePak.le(convert(dir, bc7Large, null, false));
        check(bc7DropHdr.getInt(16) == 99);
        check(bc7DropHdr.getShort(8) == 1024 && bc7DropHdr.getShort(10) == 1024);
        check(Byte.toUnsignedInt(bc7DropHdr.get(15)) == 32);

        // Single-mip 2048x2048 BC7 (4 MB exact, no lower mip) is cleanly rejected.
        try {
            convert(dir, bc7Texture(2048, 2048, 1, 99), null, false);
            throw new AssertionError("Expected 4 MB pool limit rejection for 1-mip 2048x2048 BC7");
        } catch (IOException expected) {
            check(expected.getMessage().contains("4 MB pool limit"));
        }
    }

    private static byte[] rgbaTexture(int w, int h, int levels, int fmt) {
        int bytes = 40 + 16 * levels;
        for (int i = 0; i < levels; i++)
            bytes += Math.max(1, w >> i) * Math.max(1, h >> i) * 4;
        ByteBuffer b = RisePak.le(new byte[bytes]);
        b.putInt(0x00584554).putInt(28).putShort((short) w).putShort((short) h).putShort((short) 1);
        b.put((byte) 1).put((byte) (16 * levels)).putInt(fmt).putInt(-1);
        int offset = 40 + 16 * levels;
        b.position(40);
        for (int i = 0; i < levels; i++) {
            int mw = Math.max(1, w >> i), mh = Math.max(1, h >> i);
            int pitch = mw * 4, size = pitch * mh;
            b.putLong(offset).putInt(pitch).putInt(size);
            for (int y = 0; y < mh; y++) {
                for (int x = 0; x < mw; x++) {
                    int p = offset + (y * mw + x) * 4;
                    b.put(p, (byte) ((x * 255) / Math.max(1, mw - 1)));
                    b.put(p + 1, (byte) ((y * 255) / Math.max(1, mh - 1)));
                    b.put(p + 2, (byte) (((x ^ y) * 255) / Math.max(1, mw)));
                    b.put(p + 3, (byte) ((x < mw / 4) ? 0 : ((x * 255) / Math.max(1, mw - 1))));
                }
            }
            offset += size;
        }
        return b.array();
    }

    private static byte[] bc7Texture(int w, int h, int levels, int fmt) {
        int bytes = 40 + 16 * levels;
        for (int i = 0; i < levels; i++)
            bytes += ((Math.max(1, w >> i) + 3) / 4) * ((Math.max(1, h >> i) + 3) / 4) * 16;
        ByteBuffer b = RisePak.le(new byte[bytes]);
        b.putInt(0x00584554).putInt(28).putShort((short) w).putShort((short) h).putShort((short) 1);
        b.put((byte) 1).put((byte) (16 * levels)).putInt(fmt).putInt(-1);
        int offset = 40 + 16 * levels;
        b.position(40);
        for (int i = 0; i < levels; i++) {
            int bw = (Math.max(1, w >> i) + 3) / 4, bh = (Math.max(1, h >> i) + 3) / 4;
            int pitch = bw * 16, size = pitch * bh;
            b.putLong(offset).putInt(pitch).putInt(size);
            Arrays.fill(b.array(), offset, offset + size, (byte) (0x33 + i));
            offset += size;
        }
        return b.array();
    }
}
