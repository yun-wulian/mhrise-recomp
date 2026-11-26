package io.github.iamwilmar.mhriseport;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

// Run with -Xmx48m so a separate heap object for every byte in a slot cannot pass.
public final class SaveDataMemoryTest {
    private static ByteBuffer array(int size, int count, int bodySize) {
        ByteBuffer data = ByteBuffer.allocate(bodySize).order(ByteOrder.LITTLE_ENDIAN);
        data.putInt(100).putInt(1).putInt(101); // root, field count, class
        data.putInt(102).putInt(-1); // array field
        data.putInt(1).putInt(size).putInt(count).putInt(0);
        return data;
    }

    private static void roundTrip(byte[] body) throws Exception {
        byte[] file = SaveData.switchFile(SaveData.SLOT, body);
        SaveData.Opened slot = SaveData.open(SaveData.SLOT, file, new long[0], null, -1);
        slot.drop();
        if (slot.body != null || slot.roots != null) throw new AssertionError("slot still retains parsed data");
        if (!Arrays.equals(body, SaveData.write(slot.roots(), SaveData.SWITCH_BASE)))
            throw new AssertionError("reopened slot did not round trip");
    }

    public static void main(String[] args) throws Exception {
        int count = 2_000_000;
        ByteBuffer large = array(1, count, 36 + count);
        while (large.hasRemaining()) large.put((byte) large.position());
        roundTrip(large.array());

        // With the Switch file header, the two 12-byte structs begin at body offsets 36 and 56.
        ByteBuffer structs = array(12, 2, 68);
        for (int offset : new int[] {36, 56})
            for (int i = 0; i < 12; i++) structs.put(offset + i, (byte) (offset + i));
        roundTrip(structs.array());
        roundTrip(array(1, 0, 36).array());
    }
}
