package com.gabarsolon.questir;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.KeyFactory;
import java.security.PrivateKey;
import java.security.interfaces.RSAPrivateCrtKey;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.Base64;

/**
 * Minimal adb client that speaks the local root channel used by FuguQuest root.
 *
 * FuguQuest root (Singularity) does not provide a su daemon: it only makes adbd
 * uid 0. Access is granted to any adb client whose RSA public key is listed in
 * /data/misc/adb/adb_keys, a file in /data that therefore survives reboot. This
 * class performs the adb wire protocol over loopback (127.0.0.1:5555) with the
 * keypair bundled in assets/adb, using the same mechanism the Singularity app
 * uses, so Quest IR receives a root shell with no PC attached.
 *
 * No external dependency: RSA signing uses the platform JCA provider.
 */
final class AdbShell {
    private static final String TAG = "QuestIRAdb";
    private static final String HOST = "127.0.0.1";
    private static final int PORT = 5555;
    private static final int CONNECT_TIMEOUT_MS = 3000;
    // Banner and auth: adbd answers at once when root is live. Without root (or while
    // Singularity restarts adbd) it may not answer at all; fail fast then, so the app
    // stays responsive. Commands themselves may take up to READ_TIMEOUT_MS.
    private static final int HANDSHAKE_TIMEOUT_MS = 4000;
    private static final int READ_TIMEOUT_MS = 60000;
    // Largest packet, announced to adbd in CNXN. It drops the connection without a word
    // when a command (one OPEN packet) is longer; 4096 was too small for the colour modes.
    private static final int MAX_DATA = 256 * 1024;

    private static final int AUTH_SIGNATURE = 2;
    private static final int AUTH_RSAPUBLICKEY = 3;

    // adb signs the auth token as a pre-computed SHA-1 digest: an RSA PKCS#1 v1.5
    // signature over (SHA-1 DigestInfo prefix || token). This is NOT SHA1withRSA,
    // which would hash the 20-byte token again and never match. The 15-byte ASN.1
    // DigestInfo prefix that precedes a raw SHA-1 digest:
    private static final byte[] SHA1_DIGEST_INFO = {
        0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e,
        0x03, 0x02, 0x1a, 0x05, 0x00, 0x04, 0x14
    };

    private static PrivateKey cachedKey;
    private static byte[] cachedPub;

    private AdbShell() { }

    /**
     * Loads this install's private key, generating and persisting a fresh 2048-bit
     * RSA key on first run. The key never leaves the app's private storage, so no
     * secret is shipped in the APK; the matching public key is authorised once with
     * {@link #writeBootstrap}. File is in getFilesDir() (0700, app uid only).
     */
    static synchronized void loadKey(Context context) throws Exception {
        if (cachedKey != null) return;
        File file = new File(context.getFilesDir(), "questir_adbkey.pk8");
        if (file.exists()) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            try (InputStream in = new FileInputStream(file)) {
                byte[] block = new byte[4096];
                int size;
                while ((size = in.read(block)) >= 0) out.write(block, 0, size);
            }
            cachedKey = KeyFactory.getInstance("RSA").generatePrivate(new PKCS8EncodedKeySpec(out.toByteArray()));
        } else {
            java.security.KeyPairGenerator generator = java.security.KeyPairGenerator.getInstance("RSA");
            generator.initialize(2048);
            cachedKey = generator.generateKeyPair().getPrivate();
            try (OutputStream out = new FileOutputStream(file)) { out.write(cachedKey.getEncoded()); }
        }
    }

    /** The adb_keys line for this install: Android-format public key plus a name. */
    static synchronized String keyLine(Context context) throws Exception {
        loadKey(context);
        return Base64.getEncoder().encodeToString(publicKey()) + " questir@quest";
    }

    /**
     * Writes this install's public-key line to a file and returns its path, for a
     * one-time append to /data/misc/adb/adb_keys from a rooted shell (e.g. the
     * Singularity rooted terminal). adbd reloads adb_keys per connection, so no
     * reboot is needed; the entry lives in /data and persists across reboots.
     */
    static String writeBootstrap(Context context) throws Exception {
        File file = new File(context.getFilesDir(), "questir_adb_key.txt");
        try (OutputStream out = new FileOutputStream(file)) {
            out.write((keyLine(context) + "\n").getBytes(StandardCharsets.UTF_8));
        }
        return file.getAbsolutePath();
    }

    /** Shell result: stdout text and the exit status. */
    static final class Result {
        final String stdout;
        final int exit;
        Result(String stdout, int exit) { this.stdout = stdout; this.exit = exit; }
    }

    /** True when a root shell on 127.0.0.1:5555 answers with this key. */
    static boolean available(Context context) {
        try {
            loadKey(context);
            Result result = exec("id -u");
            return result.exit == 0 && result.stdout.trim().equals("0");
        } catch (Exception ignored) {
            return false;
        }
    }

    /** Runs a command in the adb shell and returns stdout plus exit status. */
    static Result exec(String command) throws Exception {
        Log.d(TAG, "exec: " + command);
        try { return exec("shell,v2,raw:" + command.replace('\n', ' '), true); }
        catch (NotConnected noRoot) { throw noRoot; }  // retrying as plain shell cannot help
        catch (Exception v2) {
            Log.d(TAG, "shell_v2 attempt failed: " + v2);
            return exec("shell:" + command.replace('\n', ' '), false);
        }
    }

    /** adbd did not take the connection: not listening, no answer, or the key refused. */
    static final class NotConnected extends IOException {
        NotConnected(String message) { super(message); }
    }

    private static Result exec(String destination, boolean v2) throws Exception {
        try (Socket socket = new Socket()) {
            try {
                socket.connect(new InetSocketAddress(HOST, PORT), CONNECT_TIMEOUT_MS);
            } catch (IOException error) {
                throw new NotConnected("adbd not reachable on " + HOST + ":" + PORT + " (" + error.getMessage() + ")");
            }
            socket.setSoTimeout(HANDSHAKE_TIMEOUT_MS);
            socket.setTcpNoDelay(true);
            Log.d(TAG, "connected to " + HOST + ":" + PORT);
            OutputStream out = socket.getOutputStream();
            InputStream in = socket.getInputStream();

            // Loopback adbd waits for the client banner before it answers.
            byte[] features = "host::features=shell_v2,cmd".getBytes(StandardCharsets.UTF_8);
            writeMessage(out, "CNXN", 0x01000001, MAX_DATA, features);
            Log.d(TAG, "CNXN sent");

            byte[] banner;
            try { banner = readMessage(in); }
            catch (IOException error) { throw new NotConnected("adbd did not answer (" + error.getMessage() + ")"); }
            Log.d(TAG, "reply: " + command(banner) + " payload=" + new String(payload(banner), StandardCharsets.UTF_8));
            if ("AUTH".equals(command(banner))) {
                byte[] token = payload(banner);
                Log.d(TAG, "auth challenge, token " + token.length + " bytes, signing");
                byte[] next;
                try {
                    byte[] sig = sign(token);
                    Log.d(TAG, "signature " + sig.length + " bytes, sending");
                    writeMessage(out, "AUTH", AUTH_SIGNATURE, 0, sig);
                    next = readMessage(in);
                } catch (IOException error) {
                    throw new NotConnected("adb auth failed: " + error.getMessage());
                }
                Log.d(TAG, "auth reply: " + command(next) + " arg0=" + arg0(next)
                        + " payload=" + next.length);
                if ("AUTH".equals(command(next))) {
                    // adbd re-challenges when it does not know the key: offer the public key.
                    byte[] pub = publicKey();
                    byte[] keyLine = (Base64.getEncoder().encodeToString(pub)
                            + " questir@quest\u0000").getBytes(StandardCharsets.UTF_8);
                    writeMessage(out, "AUTH", AUTH_RSAPUBLICKEY, 0, keyLine);
                    try { next = readMessage(in); }
                    catch (IOException error) { throw new NotConnected("adbd does not know this app's key; run Root setup"); }
                    Log.d(TAG, "after pubkey: " + command(next));
                    if ("AUTH".equals(command(next))) throw new NotConnected("adb denied the bundled key");
                }
                banner = next;
            }
            if (!"CNXN".equals(command(banner))) throw new NotConnected("unexpected banner: " + command(banner));
            socket.setSoTimeout(READ_TIMEOUT_MS);

            Log.d(TAG, "open: " + destination);
            final int localId = 1;
            // adb service strings are null-terminated.
            byte[] service = (destination + "\u0000").getBytes(StandardCharsets.UTF_8);
            int limit = Math.min(MAX_DATA, arg1(banner));
            if (service.length > limit)
                throw new IOException("command of " + service.length + " bytes is over adbd's limit of " + limit);
            writeMessage(out, "OPEN", localId, 0, service);

            ByteArrayOutputStream stdout = new ByteArrayOutputStream();
            byte[] pending = new byte[0];   // undecoded shell_v2 bytes carried across WRTE frames
            int exit = 0;
            boolean open = true;
            while (open) {
                byte[] message = readMessage(in);
                String commandText = command(message);
                if ("WRTE".equals(commandText)) {
                    int remoteId = arg0(message);
                    byte[] data = payload(message);
                    // Flow control: adbd blocks after filling its window without an OKAY ack.
                    writeMessage(out, "OKAY", localId, remoteId, new byte[0]);
                    if (v2) {
                        byte[] merged = new byte[pending.length + data.length];
                        System.arraycopy(pending, 0, merged, 0, pending.length);
                        System.arraycopy(data, 0, merged, pending.length, data.length);
                        // shell_v2 packet: 1-byte id, 4-byte LE length, payload.
                        // id 1 = stdout, 2 = stderr, 3 = exit (1-byte code).
                        int off = 0;
                        while (merged.length - off >= 5) {
                            int id = merged[off] & 0xff;
                            int len = ByteBuffer.wrap(merged, off + 1, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
                            if (len < 0 || merged.length - off - 5 < len) break;   // wait for the rest
                            int body = off + 5;
                            if (id == 1) stdout.write(merged, body, len);
                            else if (id == 3 && len >= 1) exit = merged[body] & 0xff;
                            off = body + len;
                        }
                        pending = java.util.Arrays.copyOfRange(merged, off, merged.length);
                    } else {
                        stdout.write(data, 0, data.length);
                    }
                } else if ("OKAY".equals(commandText)) {
                    // stream accepted by adbd; nothing to do
                } else if ("CLSE".equals(commandText)) {
                    Log.d(TAG, "CLSE received");
                    try { writeMessage(out, "CLSE", localId, arg0(message), new byte[0]); }
                    catch (IOException ignored) { }
                    open = false;
                } else {
                    Log.d(TAG, "unexpected frame: " + commandText + " -> stopping");
                    open = false;
                }
            }
            return new Result(stdout.toString("UTF-8"), v2 ? exit : 0);
        } catch (Exception error) {
            Log.d(TAG, "transport failure: " + error);
            throw error;
        }
    }

    private static byte[] sign(byte[] token) throws Exception {
        javax.crypto.Cipher cipher = javax.crypto.Cipher.getInstance("RSA/ECB/PKCS1Padding");
        cipher.init(javax.crypto.Cipher.ENCRYPT_MODE, cachedKey);
        byte[] message = new byte[SHA1_DIGEST_INFO.length + token.length];
        System.arraycopy(SHA1_DIGEST_INFO, 0, message, 0, SHA1_DIGEST_INFO.length);
        System.arraycopy(token, 0, message, SHA1_DIGEST_INFO.length, token.length);
        return cipher.doFinal(message);
    }

    /**
     * The adb public key in Android's own 524-byte RSAPublicKey format (NOT X.509):
     * uint32 word count, uint32 n0inv, modulus[64] and rr[64] as little-endian
     * 32-bit words, then uint32 exponent. adbd stores and compares keys in this form.
     */
    private static synchronized byte[] publicKey() throws Exception {
        if (cachedPub != null) return cachedPub;
        RSAPrivateCrtKey key = (RSAPrivateCrtKey) cachedKey;
        BigInteger modulus = key.getModulus();
        BigInteger exponent = key.getPublicExponent();
        final int words = 64;   // 2048-bit key
        BigInteger r32 = BigInteger.ONE.shiftLeft(32);
        long n0inv = r32.subtract(modulus.mod(r32).modInverse(r32)).longValue() & 0xffffffffL;
        BigInteger r = BigInteger.ONE.shiftLeft(32 * words);
        BigInteger rr = r.multiply(r).mod(modulus);
        ByteBuffer buffer = ByteBuffer.allocate(4 + 4 + words * 4 + words * 4 + 4).order(ByteOrder.LITTLE_ENDIAN);
        buffer.putInt(words);
        buffer.putInt((int) n0inv);
        putWords(buffer, modulus, words);
        putWords(buffer, rr, words);
        buffer.putInt(exponent.intValue());
        cachedPub = buffer.array();
        return cachedPub;
    }

    private static void putWords(ByteBuffer buffer, BigInteger value, int words) {
        BigInteger mask = BigInteger.valueOf(0xffffffffL);
        for (int i = 0; i < words; i++) {
            buffer.putInt(value.and(mask).intValue());
            value = value.shiftRight(32);
        }
    }

    // ---- adb packet framing (amessage: command, arg0, arg1, len, check, magic) ----
    private static byte[] readMessage(InputStream in) throws IOException {
        byte[] head = readFully(in, 24);
        int len = ByteBuffer.wrap(head, 12, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
        byte[] data = len > 0 ? readFully(in, len) : new byte[0];
        byte[] frame = new byte[24 + data.length];
        System.arraycopy(head, 0, frame, 0, 24);
        System.arraycopy(data, 0, frame, 24, data.length);
        return frame;
    }

    private static void writeMessage(OutputStream out, String command, int arg0, int arg1, byte[] data)
            throws IOException {
        byte[] name = command.getBytes(StandardCharsets.US_ASCII);
        byte[] head = ByteBuffer.allocate(24).order(ByteOrder.LITTLE_ENDIAN)
                .put(name)
                .putInt(arg0)
                .putInt(arg1)
                .putInt(data.length)
                .putInt(checksum(data))
                .putInt(bytesToInt(name) ^ 0xffffffff)
                .array();
        out.write(head);
        out.write(data);
        out.flush();
    }

    /** adb payload checksum: Fletcher-32 as used by the adb protocol. */
    private static int checksum(byte[] data) {
        int low = 0, high = 0;
        for (byte b : data) {
            low = (low + (b & 0xff)) % 255;
            high = (high + low) % 255;
        }
        return (high << 8) | low;
    }

    private static byte[] readFully(InputStream in, int count) throws IOException {
        byte[] buffer = new byte[count];
        int read = 0;
        while (read < count) {
            int size = in.read(buffer, read, count - read);
            if (size < 0) throw new IOException("adb connection closed after " + read + " of " + count + " bytes");
            read += size;
        }
        return buffer;
    }

    private static String command(byte[] frame) {
        return new String(frame, 0, 4, StandardCharsets.US_ASCII);
    }

    /** arg0 of a received packet (little-endian). */
    private static int arg0(byte[] frame) {
        return ByteBuffer.wrap(frame, 4, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }

    private static int arg1(byte[] frame) {
        return ByteBuffer.wrap(frame, 8, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }

    private static byte[] payload(byte[] frame) {
        int len = ByteBuffer.wrap(frame, 12, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
        byte[] data = new byte[len];
        System.arraycopy(frame, 24, data, 0, len);
        return data;
    }

    private static int bytesToInt(byte[] bytes) {
        return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }
}
