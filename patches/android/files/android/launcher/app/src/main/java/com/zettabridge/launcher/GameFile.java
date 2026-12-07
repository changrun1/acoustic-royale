package com.zettabridge.launcher;

import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.Enumeration;
import java.util.zip.Adler32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * The game is not part of this app: the player supplies AstralRoyale's 1.9.2 client and it is adapted here.
 * The client gets the address of the server on this phone, and its loader for online play (Frida) is taken out.
 * The server reads the card tables from the same file. Pure Java, so it can be tried on a PC: GameFile in.apk out.apk
 */
final class GameFile {
    static final String NAME = "astralroyale_1.9.2.apk";

    private static final String DEX = "classes.dex";
    private static final long DEX_CRC = 0x6cc655caL;
    /** {offset, length} of the calls to remove: loading the Frida gadget, and two that crash outside a normal installation */
    private static final int[][] DEX_NOPS = {{0x4a34be, 10}, {0x4aaf96, 6}, {0x4ab4b8, 6}};
    private static final String LIB = "lib/armeabi-v7a/libg.so";
    private static final long LIB_CRC = 0x3dfc0e82L;
    private static final int LIB_HOST = 0x43543b;
    private static final String OLD_HOST = "game.clashroyaleapp.com", NEW_HOST = "127.0.0.1";

    private GameFile() {}

    static void adapt(File in, File out) throws IOException {
        try (ZipFile zip = new ZipFile(in)) {
            if (crc(zip, DEX) != DEX_CRC || crc(zip, LIB) != LIB_CRC) {
                throw new ZipException("another file");
            }
            try (ZipOutputStream to = new ZipOutputStream(new BufferedOutputStream(new FileOutputStream(out), 1 << 16))) {
                to.setLevel(1);   // most of it is compressed already
                for (Enumeration<? extends ZipEntry> e = zip.entries(); e.hasMoreElements();) {
                    ZipEntry entry = e.nextElement();
                    String name = entry.getName();
                    if (entry.isDirectory() || name.startsWith("META-INF/") || name.startsWith("lib/x86/")
                            || name.startsWith("lib/armeabi-v7a/libgg.")) {
                        continue;
                    }
                    to.putNextEntry(new ZipEntry(name));
                    try (InputStream from = zip.getInputStream(entry)) {
                        if (name.equals(DEX)) to.write(dex(read(from)));
                        else if (name.equals(LIB)) to.write(lib(read(from)));
                        else copy(from, to);
                    }
                    to.closeEntry();
                }
            }
        } catch (ZipException e) {
            throw new IOException("這個檔案不是 " + NAME, e);
        }
    }

    /** Card and level tables for the server, as GameAssets/csv_logic/*.csv below dir */
    static void extractTables(File apk, File dir) throws IOException {
        String from = "assets/csv_logic/";
        File out = new File(dir, "GameAssets/csv_logic");
        if (!out.isDirectory() && !out.mkdirs()) throw new IOException("cannot create " + out);
        int n = 0;
        try (ZipFile zip = new ZipFile(apk)) {
            for (Enumeration<? extends ZipEntry> e = zip.entries(); e.hasMoreElements();) {
                ZipEntry entry = e.nextElement();
                String name = entry.getName();
                if (!name.startsWith(from) || !name.endsWith(".csv") || name.indexOf('/', from.length()) >= 0) continue;
                try (InputStream in = zip.getInputStream(entry)) {
                    PluginFiles.copyAtomic(in, new File(out, name.substring(from.length())));
                }
                n++;
            }
        }
        if (n == 0) throw new IOException("no card tables in " + apk);
    }

    private static byte[] dex(byte[] d) throws IOException {
        for (int[] r : DEX_NOPS) Arrays.fill(d, r[0], r[0] + r[1], (byte) 0);
        try {
            MessageDigest sha = MessageDigest.getInstance("SHA-1");
            sha.update(d, 32, d.length - 32);
            System.arraycopy(sha.digest(), 0, d, 12, 20);
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        Adler32 sum = new Adler32();
        sum.update(d, 12, d.length - 12);
        for (int i = 0; i < 4; i++) d[8 + i] = (byte) (sum.getValue() >> (8 * i));
        return d;
    }

    private static byte[] lib(byte[] d) {
        Arrays.fill(d, LIB_HOST, LIB_HOST + OLD_HOST.length(), (byte) 0);
        System.arraycopy(NEW_HOST.getBytes(StandardCharsets.US_ASCII), 0, d, LIB_HOST, NEW_HOST.length());
        return d;
    }

    private static long crc(ZipFile zip, String name) {
        ZipEntry e = zip.getEntry(name);
        return e == null ? -1 : e.getCrc();
    }

    private static byte[] read(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        copy(in, out);
        return out.toByteArray();
    }

    private static void copy(InputStream in, OutputStream out) throws IOException {
        byte[] buf = new byte[1 << 16];
        int n;
        while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
    }

    public static void main(String[] a) throws IOException {
        adapt(new File(a[0]), new File(a[1]));
        if (a.length > 2) extractTables(new File(a[1]), new File(a[2]));
    }
}
