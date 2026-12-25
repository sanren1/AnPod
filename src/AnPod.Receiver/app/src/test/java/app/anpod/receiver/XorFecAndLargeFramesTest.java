package app.anpod.receiver;

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.anpod.server.FloatPcmFrameQueue;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;
import org.junit.Test;

public final class XorFecAndLargeFramesTest {
    private static final long SESSION_ID = 0x1122334455667788L;

    @Test
    public void capabilityConstantsMatchCrossPlatformContract() {
        assertEquals(0x0002_0000, P5cControlProtocol.CAP_STREAM_LARGE_FRAMES);
        assertEquals(0x0004_0000, P5cControlProtocol.CAP_UDP_XOR_FEC);
        assertEquals(8192, UdpPacketDecoder.MAX_STREAM_PLAINTEXT_BYTES);
        assertEquals(8242, UdpPacketDecoder.MAX_STREAM_DATAGRAM_BYTES);
        assertEquals(4, UdpPacketDecoder.TYPE_FEC_XOR);
        assertEquals(1137, UdpPacketDecoder.MAX_FEC_PAYLOAD_BYTES);
    }

    @Test
    public void udpXorFecRecoversSingleLostPcm16V1PacketBitExact() throws Exception {
        byte[] key = sequenceKey(0x21);
        int packetFrames = 100;
        int payloadLen = packetFrames * 4;
        int groupSize = 4;
        byte[][] payloads = new byte[groupSize][payloadLen];
        for (int s = 0; s < groupSize; s++) {
            for (int i = 0; i < payloadLen; i++) {
                payloads[s][i] = (byte) ((s * 53 + i * 17 + 7) & 0xff);
            }
        }
        byte[] xor = xorAll(payloads);
        UdpPcmQueue queue = new UdpPcmQueue(48_000, 2, "lowlatency");
        UdpSessionContext ctx = new UdpSessionContext(
                new InetSocketAddress("127.0.0.1", 0),
                new InetSocketAddress("127.0.0.1", 50000),
                SESSION_ID, key, "lowlatency");
        try (AnpdAudioIngress ingress = AnpdAudioIngress.udp(ctx, queue, null)) {
            byte[] fmtPayload = ByteBuffer.allocate(7).order(ByteOrder.BIG_ENDIAN)
                    .put((byte) 1).putShort((short) 2).putInt(48_000).array();
            byte[] fmt = sealPacket(1, key, 0, 0, UdpPacketDecoder.FORMAT, fmtPayload);
            assertEquals(AnpdAudioIngress.Result.FORMAT, ingress.accept(fmt, fmt.length));

            int missingSlot = 1;
            long seq = 1;
            for (int s = 0; s < groupSize; s++) {
                if (s == missingSlot) continue;
                byte[] pkt = sealPacket(1, key, seq++, (long) s * packetFrames,
                        UdpPacketDecoder.AUDIO, payloads[s]);
                assertEquals(AnpdAudioIngress.Result.AUDIO, ingress.accept(pkt, pkt.length));
            }
            byte[] fecPayload = buildFecPayload(0L, packetFrames, groupSize, xor);
            byte[] fec = sealPacket(1, key, seq, 0L, UdpPacketDecoder.TYPE_FEC_XOR, fecPayload);
            assertEquals(AnpdAudioIngress.Result.FEC, ingress.accept(fec, fec.length));

            assertEquals(1L, ingress.fecRecoveredPackets());
            assertEquals(packetFrames, ingress.fecRecoveredFrames());
            assertEquals(groupSize, queue.size());
            for (int s = 0; s < groupSize; s++) {
                UdpPcmQueue.AudioPacket taken = queue.take();
                assertEquals((long) s * packetFrames, taken.frameIndex);
                assertArrayEquals(payloads[s], taken.payload);
            }
        } finally {
            ctx.destroy();
        }
    }

    @Test
    public void udpXorFecRecoversFloat32V2WhenFecArrivesBeforeFinalPacket() throws Exception {
        byte[] key = sequenceKey(0x42);
        UdpPacketDecoder.AudioFormatV2 format = UdpPacketDecoder.AudioFormatV2.forProfile(4, 1);
        int packetFrames = 120;
        int payloadLen = packetFrames * format.frameBytes;
        int groupSize = 4;
        int[] bitPatterns = {
                0x3f800000, 0xbf000000, 0x00000001, 0x80000000,
                0x7f7fffff, 0x80000001, 0x3eaaaaab, 0x00800000
        };
        byte[][] payloads = new byte[groupSize][payloadLen];
        for (int s = 0; s < groupSize; s++) {
            ByteBuffer bb = ByteBuffer.wrap(payloads[s]).order(ByteOrder.LITTLE_ENDIAN);
            for (int sample = 0; sample < packetFrames * 2; sample++) {
                bb.putInt(bitPatterns[(s * 3 + sample) % bitPatterns.length]);
            }
        }
        byte[] xor = xorAll(payloads);
        FloatPcmFrameQueue queue = new FloatPcmFrameQueue(48_000, true,
                UdpPacketDecoder.MAX_PLAINTEXT_BYTES / format.frameBytes);
        java.net.DatagramSocket sock = new java.net.DatagramSocket(
                new InetSocketAddress("127.0.0.1", 0));
        UdpSessionContext ctxV2 = new UdpSessionContext(sock,
                new InetSocketAddress("127.0.0.1", 50001),
                SESSION_ID, key, format);
        try (AnpdAudioIngress ingress = AnpdAudioIngress.udp(ctxV2, null, queue)) {
            byte[] fmt = sealPacket(2, key, 0, 0, UdpPacketDecoder.FORMAT, format.encode());
            assertEquals(AnpdAudioIngress.Result.FORMAT, ingress.accept(fmt, fmt.length));

            long baseFrame = 4800L;
            byte[] p0 = sealPacket(2, key, 1, baseFrame, UdpPacketDecoder.AUDIO, payloads[0]);
            byte[] p1 = sealPacket(2, key, 2, baseFrame + packetFrames, UdpPacketDecoder.AUDIO, payloads[1]);
            byte[] fec = sealPacket(2, key, 3, baseFrame, UdpPacketDecoder.TYPE_FEC_XOR,
                    buildFecPayload(baseFrame, packetFrames, groupSize, xor));
            byte[] p3 = sealPacket(2, key, 4, baseFrame + 3L * packetFrames, UdpPacketDecoder.AUDIO, payloads[3]);

            assertEquals(AnpdAudioIngress.Result.AUDIO, ingress.accept(p0, p0.length));
            assertEquals(AnpdAudioIngress.Result.AUDIO, ingress.accept(p1, p1.length));
            assertEquals(AnpdAudioIngress.Result.FEC, ingress.accept(fec, fec.length));
            assertEquals(0L, ingress.fecRecoveredPackets());
            assertEquals(AnpdAudioIngress.Result.AUDIO, ingress.accept(p3, p3.length));
            assertEquals(1L, ingress.fecRecoveredPackets());
            assertEquals(packetFrames, ingress.fecRecoveredFrames());
            assertEquals(groupSize * packetFrames, queue.queuedFrames());

            float[] out = new float[groupSize * packetFrames * 2];
            int totalFrames = 0;
            while (totalFrames < groupSize * packetFrames) {
                int polled = queue.poll(out, totalFrames, groupSize * packetFrames - totalFrames);
                assertTrue(polled > 0);
                totalFrames += polled;
            }
            for (int s = 0; s < groupSize; s++) {
                ByteBuffer expected = ByteBuffer.wrap(payloads[s]).order(ByteOrder.LITTLE_ENDIAN);
                for (int sample = 0; sample < packetFrames * 2; sample++) {
                    assertEquals("slot " + s + " sample " + sample,
                            expected.getInt(),
                            Float.floatToRawIntBits(out[(s * packetFrames * 2) + sample]));
                }
            }
        } finally {
            ctxV2.destroy();
        }
    }

    @Test
    public void udpXorFecRejectsInvalidGroupSizeAndLengthAndNoLossDoesZeroWork() throws Exception {
        byte[] key = sequenceKey(0x63);
        UdpPacketDecoder.AudioFormatV2 format = UdpPacketDecoder.AudioFormatV2.forProfile(4, 1);
        int packetFrames = 10;
        int payloadLen = packetFrames * format.frameBytes;
        byte[][] payloads = new byte[2][payloadLen];
        Arrays.fill(payloads[0], (byte) 0x01);
        Arrays.fill(payloads[1], (byte) 0x02);
        byte[] xor = xorAll(payloads);

        java.net.DatagramSocket sock = new java.net.DatagramSocket(
                new InetSocketAddress("127.0.0.1", 0));
        UdpSessionContext ctx = new UdpSessionContext(sock,
                new InetSocketAddress("127.0.0.1", 50002), SESSION_ID, key, format);
        FloatPcmFrameQueue queue = new FloatPcmFrameQueue(48_000, true,
                UdpPacketDecoder.MAX_PLAINTEXT_BYTES / format.frameBytes);
        try (AnpdAudioIngress ingress = AnpdAudioIngress.udp(ctx, null, queue)) {
            byte[] fmt = sealPacket(2, key, 0, 0, UdpPacketDecoder.FORMAT, format.encode());
            assertEquals(AnpdAudioIngress.Result.FORMAT, ingress.accept(fmt, fmt.length));

            // Invalid groupSize = 1 and 9
            byte[] badLow = sealPacket(2, key, 1, 0, UdpPacketDecoder.TYPE_FEC_XOR,
                    buildFecPayload(0, packetFrames, 1, xor));
            assertEquals(AnpdAudioIngress.Result.FORMAT_REJECTED, ingress.accept(badLow, badLow.length));
            byte[] badHigh = sealPacket(2, key, 2, 0, UdpPacketDecoder.TYPE_FEC_XOR,
                    buildFecPayload(0, packetFrames, 9, xor));
            assertEquals(AnpdAudioIngress.Result.FORMAT_REJECTED, ingress.accept(badHigh, badHigh.length));

            // No-loss case
            byte[] p0 = sealPacket(2, key, 3, 0, UdpPacketDecoder.AUDIO, payloads[0]);
            byte[] p1 = sealPacket(2, key, 4, packetFrames, UdpPacketDecoder.AUDIO, payloads[1]);
            byte[] fec = sealPacket(2, key, 5, 0, UdpPacketDecoder.TYPE_FEC_XOR,
                    buildFecPayload(0, packetFrames, 2, xor));
            assertEquals(AnpdAudioIngress.Result.AUDIO, ingress.accept(p0, p0.length));
            assertEquals(AnpdAudioIngress.Result.AUDIO, ingress.accept(p1, p1.length));
            assertEquals(AnpdAudioIngress.Result.FEC, ingress.accept(fec, fec.length));
            assertEquals(0L, ingress.fecRecoveredPackets());
            assertEquals(packetFrames * 2, queue.queuedFrames());
        } finally {
            ctx.destroy();
        }
    }

    @Test
    public void streamLargeFramesAllow8192BytesWhileUdpStrictlyRejectsOver1200Bytes() throws Exception {
        byte[] key = sequenceKey(0x77);
        UdpPacketDecoder.AudioFormatV2 format = UdpPacketDecoder.AudioFormatV2.forProfile(4, 1);
        int largeFrames = UdpPacketDecoder.MAX_STREAM_PLAINTEXT_BYTES / format.frameBytes; // 1024
        assertEquals(1024, largeFrames);
        byte[] largePayload = new byte[largeFrames * format.frameBytes];
        ByteBuffer bb = ByteBuffer.wrap(largePayload).order(ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < largeFrames * 2; i++) {
            bb.putFloat((i % 2 == 0 ? 1f : -1f) * (i / 4096f));
        }

        // Wired record stream accepts 8192B plaintext (8242B ANPD packet)
        byte[] largeAnpd = sealPacket(2, key, 1, 0, UdpPacketDecoder.AUDIO, largePayload);
        assertEquals(UdpPacketDecoder.MAX_STREAM_DATAGRAM_BYTES, largeAnpd.length);
        byte[] recordBytes = AnpuRecordCodec.encode(AnpuRecordCodec.AUDIO, largeAnpd);
        AnpuRecordCodec.Record decoded = AnpuRecordCodec.read(new ByteArrayInputStream(recordBytes));
        assertEquals(largeAnpd.length, decoded.body.length);

        FloatPcmFrameQueue streamQueue = new FloatPcmFrameQueue(48_000, true, largeFrames);
        try (AnpdAudioIngress streamIngress = AnpdAudioIngress.record(SESSION_ID, key, format, null, streamQueue)) {
            byte[] fmt = sealPacket(2, key, 0, 0, UdpPacketDecoder.FORMAT, format.encode());
            assertEquals(AnpdAudioIngress.Result.FORMAT, streamIngress.accept(fmt, fmt.length));
            assertEquals(AnpdAudioIngress.Result.AUDIO, streamIngress.accept(decoded.body, decoded.body.length));
            assertEquals(largeFrames, streamIngress.authenticatedAudioFrames());
            assertEquals(largeFrames, streamQueue.queuedFrames());

            // Wired stream rejects TYPE_FEC_XOR
            byte[] fec = sealPacket(2, key, 2, 0, UdpPacketDecoder.TYPE_FEC_XOR,
                    buildFecPayload(0, 10, 2, new byte[80]));
            assertThrows(IOException.class, () -> AnpuRecordCodec.encode(AnpuRecordCodec.AUDIO, fec));
            assertEquals(AnpdAudioIngress.Result.FORMAT_REJECTED, streamIngress.accept(fec, fec.length));
        }

        // Over 8192B plaintext rejected by record codec
        byte[] oversizedAnpd = sealPacket(2, key, 3, 0, UdpPacketDecoder.AUDIO, new byte[8192 + 8]);
        assertThrows(IOException.class, () -> AnpuRecordCodec.encode(AnpuRecordCodec.AUDIO, oversizedAnpd));

        // Wireless UDP strictly rejects > 1200B datagram
        java.net.DatagramSocket sock = new java.net.DatagramSocket(
                new InetSocketAddress("127.0.0.1", 0));
        UdpSessionContext udpCtx = new UdpSessionContext(sock,
                new InetSocketAddress("127.0.0.1", 50003), SESSION_ID, key, format);
        FloatPcmFrameQueue udpQueue = new FloatPcmFrameQueue(48_000, true,
                UdpPacketDecoder.MAX_PLAINTEXT_BYTES / format.frameBytes);
        try (AnpdAudioIngress udpIngress = AnpdAudioIngress.udp(udpCtx, null, udpQueue)) {
            byte[] slightlyOverUdp = sealPacket(2, key, 1, 0, UdpPacketDecoder.AUDIO, new byte[1152]);
            assertTrue(slightlyOverUdp.length > UdpPacketDecoder.MAX_DATAGRAM_BYTES);
            assertEquals(AnpdAudioIngress.Result.HEADER_REJECTED,
                    udpIngress.accept(slightlyOverUdp, slightlyOverUdp.length));
            assertEquals(AnpdAudioIngress.Result.HEADER_REJECTED,
                    udpIngress.accept(largeAnpd, largeAnpd.length));
        } finally {
            udpCtx.destroy();
        }
    }

    @Test
    public void floatQueueZeroInitialTargetPassesFramesImmediatelyWithoutTrimming() throws Exception {
        FloatPcmFrameQueue queue = new FloatPcmFrameQueue(48_000, true, 256, 0);
        assertEquals(0, queue.initialTargetFrames());
        float[] samples = new float[20];
        for (int i = 0; i < samples.length; i++) samples[i] = i / 100f;
        assertTrue(queue.offer(0, samples, 10));
        float[] out = new float[20];
        assertEquals(10, queue.readFrames(out, 0, 10));
        assertArrayEquals(samples, out, 0f);
        assertEquals(0L, queue.droppedFrames());
        queue.stop();
    }

    private static byte[] buildFecPayload(long baseFrameIndex, int packetFrames, int groupSize, byte[] xor) {
        return ByteBuffer.allocate(13 + xor.length).order(ByteOrder.BIG_ENDIAN)
                .putLong(baseFrameIndex)
                .putShort((short) packetFrames)
                .put((byte) groupSize)
                .putShort((short) xor.length)
                .put(xor)
                .array();
    }

    private static byte[] xorAll(byte[][] packets) {
        byte[] out = new byte[packets[0].length];
        for (byte[] p : packets) {
            for (int i = 0; i < out.length; i++) out[i] ^= p[i];
        }
        return out;
    }

    private static byte[] sequenceKey(int seed) {
        byte[] key = new byte[32];
        for (int i = 0; i < key.length; i++) key[i] = (byte) ((seed + i) & 0xff);
        return key;
    }

    private static byte[] sealPacket(int version, byte[] key, long sequence, long frameIndex,
            int type, byte[] payload) throws Exception {
        byte[] header = ByteBuffer.allocate(UdpPacketDecoder.HEADER_BYTES).order(ByteOrder.BIG_ENDIAN)
                .put(new byte[] {'A', 'N', 'P', 'D'}).put((byte) version).put((byte) type).putShort((short) 0)
                .putLong(SESSION_ID).putLong(sequence).putLong(frameIndex).putShort((short) payload.length)
                .array();
        byte[] nonce = ByteBuffer.allocate(12).order(ByteOrder.BIG_ENDIAN)
                .putInt(0x414e5048).putLong(sequence).array();
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        cipher.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(key, "AES"), new GCMParameterSpec(128, nonce));
        cipher.updateAAD(header);
        byte[] sealed = cipher.doFinal(payload);
        byte[] datagram = new byte[header.length + sealed.length];
        System.arraycopy(header, 0, datagram, 0, header.length);
        System.arraycopy(sealed, 0, datagram, header.length, sealed.length);
        return datagram;
    }
}
