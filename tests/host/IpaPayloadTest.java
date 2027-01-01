// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Set;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

public final class IpaPayloadTest {
    static final int CPU_ARM64 = 0x0100000C, CPU_X86_64 = 0x01000007;
    /** An executable a device would run: a 64-bit ARM Mach-O with no load commands. */
    static final byte[] MACHO_ARM64 = macho(CPU_ARM64);

    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    static void write(File f, byte[] data) throws IOException {
        Files.createDirectories(f.getParentFile().toPath());
        Files.write(f.toPath(), data);
    }

    static void write(File f, String data) throws IOException {
        write(f, data.getBytes(StandardCharsets.UTF_8));
    }

    /** A little-endian 64-bit Mach-O of `cputype`, with `commands` as its load commands. */
    static byte[] macho(int cputype, byte[]... commands) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int bytes = 0;
        for (byte[] command : commands) bytes += command.length;
        put32(out, 0xFEEDFACFL);              // MH_MAGIC_64
        put32(out, cputype & 0xffffffffL);
        put32(out, 0);                        // cpusubtype
        put32(out, 2);                        // MH_EXECUTE
        put32(out, commands.length);          // ncmds
        put32(out, bytes);                    // sizeofcmds
        put32(out, 0);                        // flags
        put32(out, 0);                        // reserved
        for (byte[] command : commands) out.write(command, 0, command.length);
        return out.toByteArray();
    }

    /** LC_ENCRYPTION_INFO_64, whose cryptid says whether the binary is still encrypted. */
    static byte[] encryption(int cryptid) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        put32(out, 0x2C);  // LC_ENCRYPTION_INFO_64
        put32(out, 24);    // cmdsize
        put32(out, 0);     // cryptoff
        put32(out, 0);     // cryptsize
        put32(out, cryptid);
        put32(out, 0);     // pad
        return out.toByteArray();
    }

    /** A fat file of these thin Mach-Os: a fat_header, a fat_arch each, then the slices. */
    static byte[] fat(int[] cputypes, byte[][] slices) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        put32be(out, 0xCAFEBABEL);
        put32be(out, cputypes.length);
        int at = 8 + 20 * cputypes.length;
        for (int i = 0; i < cputypes.length; i++) {
            put32be(out, cputypes[i] & 0xffffffffL);
            put32be(out, 0);  // cpusubtype
            put32be(out, at);
            put32be(out, slices[i].length);
            put32be(out, 0);  // align
            at += slices[i].length;
        }
        for (byte[] slice : slices) out.write(slice, 0, slice.length);
        return out.toByteArray();
    }

    private static void put32be(ByteArrayOutputStream out, long v) {
        for (int i = 3; i >= 0; i--) out.write((int) ((v >>> (i * 8)) & 0xff));
    }

    static File app(File staging, String name) throws IOException {
        File app = new File(staging, "Payload/" + name);
        check(app.mkdirs());
        return app;
    }

    static String xml(String bundle, String exe) {
        StringBuilder s = new StringBuilder("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                + "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                + "<plist version=\"1.0\">\n<dict>\n");
        if (bundle != null) s.append("\t<key>CFBundleIdentifier</key>\n\t<string>").append(bundle).append("</string>\n");
        if (exe != null) s.append("\t<key>CFBundleExecutable</key>\n\t<string>").append(exe).append("</string>\n");
        return s.append("\t<key>CFBundleShortVersionString</key>\n\t<string>1.0</string>\n"
                + "\t<key>UISupportedInterfaceOrientations</key>\n\t<array>\n\t\t<string>UIInterfaceOrientationPortrait</string>\n"
                + "\t</array>\n\t<key>LSRequiresIPhoneOS</key>\n\t<true/>\n</dict>\n</plist>\n").toString();
    }

    /** The same dictionary in bplist00, so the parser that takes both is exercised in both. */
    static byte[] binary(String bundle, String exe) {
        java.io.ByteArrayOutputStream objects = new java.io.ByteArrayOutputStream();
        java.util.List<Integer> offsets = new java.util.ArrayList<>();
        // 0: the top-level dictionary of four pairs, its keys and values after it.
        int keys = 1, values = 5;
        offsets.add(objects.size());
        objects.write(0xd4);
        for (int i = 0; i < 4; i++) objects.write(keys + i);
        for (int i = 0; i < 4; i++) objects.write(values + i);
        String[] key = {"CFBundleIdentifier", "CFBundleExecutable", "CFBundleVersion", "LSRequiresIPhoneOS"};
        for (String k : key) {
            offsets.add(objects.size());
            ascii(objects, k);
        }
        offsets.add(objects.size());
        ascii(objects, bundle);
        offsets.add(objects.size());
        ascii(objects, exe);
        offsets.add(objects.size());
        ascii(objects, "1.0");
        offsets.add(objects.size());
        objects.write(0x09);  // true
        byte[] body = objects.toByteArray();
        int table = 8 + body.length;
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        out.write(new byte[]{'b', 'p', 'l', 'i', 's', 't', '0', '0'}, 0, 8);
        out.write(body, 0, body.length);
        for (int offset : offsets) out.write(offset + 8);  // one byte each: absolute, past the header
        for (int i = 0; i < 6; i++) out.write(0);      // unused
        out.write(1);                                  // offsetIntSize = 1
        out.write(1);                                  // objectRefSize = 1
        out.write(new byte[]{0, 0, 0, 0, 0, 0, 0, (byte) offsets.size()}, 0, 8);
        out.write(new byte[]{0, 0, 0, 0, 0, 0, 0, 0}, 0, 8);  // top object 0
        out.write(new byte[]{0, 0, 0, 0, (byte) (table >> 24), (byte) (table >> 16), (byte) (table >> 8), (byte) table},
                0, 8);  // offset table starts here, big-endian like every other trailer field
        return out.toByteArray();
    }

    /** An ASCII string: a short one in the marker, a long one behind an inline integer count. */
    static void ascii(java.io.ByteArrayOutputStream out, String s) {
        byte[] data = s.getBytes(StandardCharsets.US_ASCII);
        if (data.length < 15) {
            out.write(0x50 | data.length);
        } else {
            out.write(0x5f);
            out.write(0x10);  // a one-byte integer
            out.write(data.length);
        }
        out.write(data, 0, data.length);
    }

    public static void main(String[] args) throws Exception {
        File home = Files.createTempDirectory("ipa-payload-test").toFile();
        try {
            // Both property list formats name the same app: nothing to report.
            for (boolean binary : new boolean[]{false, true}) {
                File staging = new File(home, binary ? "binary" : "xml");
                File app = app(staging, "Reader.app");
                write(new File(app, "Info.plist"), binary
                        ? IpaPayloadTest.binary("com.example.reader", "Reader")
                        : xml("com.example.reader", "Reader").getBytes(StandardCharsets.UTF_8));
                write(new File(app, "Reader"), MACHO_ARM64);
                check(IpaPayload.check(staging) == null);
            }

            // An archive that ended early: Payload/Reader.app is there, its Info.plist is not.
            File truncated = new File(home, "truncated");
            File app = app(truncated, "Reader.app");
            write(new File(app, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(truncated)));

            // A stream cut inside Info.plist: the file exists, its bytes are not a property list.
            File cut = new File(home, "cut");
            app = app(cut, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader").substring(0, 220));
            write(new File(app, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(cut)));

            // An empty file, and one that is a property list but not a dictionary.
            File empty = new File(home, "empty");
            app = app(empty, "Reader.app");
            write(new File(app, "Info.plist"), "");
            write(new File(app, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(empty)));
            File array = new File(home, "array");
            app = app(array, "Reader.app");
            write(new File(app, "Info.plist"), "<?xml version=\"1.0\"?>\n<plist version=\"1.0\"><array/></plist>\n");
            write(new File(app, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(array)));

            // Neither name, then an executable name that is a path, then an executable not in the bundle.
            for (String[] names : new String[][]{{null, "Reader"}, {"com.example.reader", null},
                    {"com.example.reader", "../Reader"}, {"com.example.reader", "bin/Reader"}}) {
                File bad = new File(home, "names-" + (names[0] == null ? "bundle" : names[1]));
                File dir = app(bad, "Reader.app");
                write(new File(dir, "Info.plist"), xml(names[0], names[1]));
                write(new File(dir, "Reader"), MACHO_ARM64);
                check(IpaPayload.NO_NAMES.equals(IpaPayload.check(bad)));
            }
            File missing = new File(home, "missing");
            app = app(missing, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            check(IpaPayload.NO_EXECUTABLE.equals(IpaPayload.check(missing)));
            File emptyExe = new File(home, "empty-exe");
            app = app(emptyExe, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), "");
            check(IpaPayload.NO_EXECUTABLE.equals(IpaPayload.check(emptyExe)));

            // Payload/ with no app, with two, and with only the AppleDouble of one.
            File none = new File(home, "none");
            check(new File(none, "Payload").mkdirs());
            write(new File(none, "Payload/readme.txt"), "no app here");
            check(IpaPayload.ONE_APP.equals(IpaPayload.check(none)));
            File two = new File(home, "two");
            for (String name : new String[]{"One.app", "Two.app"}) {
                File dir = app(two, name);
                write(new File(dir, "Info.plist"), xml("com.example." + name, name.substring(0, name.length() - 4)));
                write(new File(dir, name.substring(0, name.length() - 4)), MACHO_ARM64);
            }
            check(IpaPayload.ONE_APP.equals(IpaPayload.check(two)));
            // macOS leaves ._Name beside Name when it zips: the installer drops those before it
            // publishes, so the daemon counts the one app. What it keeps, the check refuses.
            check(IpaPayload.sidecar("Payload/._Reader.app"));
            check(IpaPayload.sidecar("Payload/Reader.app/._CodeSignature"));
            check(IpaPayload.sidecar("Payload/._Reader.app/"));
            check(!IpaPayload.sidecar("Payload/Reader.app"));
            check(!IpaPayload.sidecar("Payload/Reader.app/Reader"));
            check(!IpaPayload.sidecar("Payload/Reader.app/Reader.app"));
            // A .app that is a file, not a directory.
            File file = new File(home, "file-app");
            write(new File(file, "Payload/Reader.app"), "not a directory");
            check(IpaPayload.ONE_APP.equals(IpaPayload.check(file)));

            // An XML dictionary that parses but is not a property list: a key with no value
            // before the next one, a value with no key, and a key left at the end.
            for (String body : new String[]{
                    "<key>CFBundleIdentifier</key><key>CFBundleExecutable</key><string>Reader</string>",
                    "<string>Reader</string><key>CFBundleIdentifier</key><string>com.example.reader</string>",
                    "<key>CFBundleIdentifier</key><string>com.example.reader</string><key>CFBundleExecutable</key>"}) {
                File malformed = new File(home, "malformed-" + Math.abs(body.hashCode()));
                File dir = app(malformed, "Reader.app");
                write(new File(dir, "Info.plist"), "<?xml version=\"1.0\"?>\n<plist version=\"1.0\"><dict>"
                        + body + "</dict></plist>\n");
                write(new File(dir, "Reader"), MACHO_ARM64);
                check(IpaPayload.BAD_INFO.equals(IpaPayload.check(malformed)));
            }

            // The offset table of a binary property list stops before the trailer, so a count
            // larger than the table holds, or a reference past the last object, is not readable.
            File shortTable = new File(home, "short-table");
            File dir = app(shortTable, "Reader.app");
            byte[] counted = binary("com.example.reader", "Reader");
            counted[counted.length - 32 + 15]++;  // one more object than the table has offsets for
            write(new File(dir, "Info.plist"), counted);
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(shortTable)));
            File badRef = new File(home, "bad-ref");
            dir = app(badRef, "Reader.app");
            byte[] referenced = binary("com.example.reader", "Reader");
            referenced[8 + 1] = (byte) 200;  // the first key of the dictionary points at no object
            write(new File(dir, "Info.plist"), referenced);
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(badRef)));
            // A reference that names an existing object whose offset is past the object region:
            // the last offset belongs to LSRequiresIPhoneOS, whose value nothing here wants, but
            // an offset that points nowhere is not the same as a value that is not a string.
            File badOffset = new File(home, "bad-offset");
            dir = app(badOffset, "Reader.app");
            byte[] offset = binary("com.example.reader", "Reader");
            offset[offset.length - 32 - 9 + 8] = (byte) 0xff;  // the ninth of nine one-byte offsets
            write(new File(dir, "Info.plist"), offset);
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(badOffset)));

            // Valid UTF-16BE bplist00 Info.plist passes check().
            File utf16Ok = new File(home, "utf16-ok");
            dir = app(utf16Ok, "Reader.app");
            write(new File(dir, "Info.plist"), binaryUtf16("com.example.reader", "Reader"));
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.check(utf16Ok) == null);

            // UTF-16BE string length 0x4000_0000_0000_0001 overflows length * 2 to +2 if unchecked.
            File utf16Overflow = new File(home, "utf16-overflow");
            dir = app(utf16Overflow, "Reader.app");
            write(new File(dir, "Info.plist"), binaryUtf16Overflow());
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(utf16Overflow)));

            // Dictionary key/value refs spilling past the offset table start (into offsets <= trailer).
            File dictSpill = new File(home, "dict-spill");
            dir = app(dictSpill, "Reader.app");
            write(new File(dir, "Info.plist"), binaryDictSpill());
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(dictSpill)));

            // CFBundleExecutable containing NUL must be rejected as NO_NAMES.
            File nulExe = new File(home, "nul-exe");
            dir = app(nulExe, "Reader.app");
            write(new File(dir, "Info.plist"), binary("com.example.reader", "Read\0er"));
            write(new File(dir, "Reader"), MACHO_ARM64);
            check(IpaPayload.NO_NAMES.equals(IpaPayload.check(nulExe)));

            // No Payload/ at all is the caller's own failure, not this check's.
            File bare = new File(home, "bare");
            check(bare.mkdirs());
            check(IpaPayload.ONE_APP.equals(IpaPayload.check(bare)));

            // Central-directory UNIX S_IFLNK discovery and ZIP64/error fallback.
            File symlinkZip = new File(home, "symlinks.ipa");
            write(symlinkZip, zipWithEntries(new Object[][]{
                    {"Payload/Reader.app/Reader", 3, 0100755, "Mach-O"},
                    {"Payload/Reader.app/Frameworks/", 3, 0040755, ""},
                    {"Payload/Reader.app/dos-mode", 0, 0120777, "ignored"},
                    {"Payload/Reader.app/Frameworks/Bar.framework/Bar", 3, 0120777, "Versions/Current/Bar"},
                    {"./Payload/Reader.app/Frameworks/Bar.framework/Versions/Current", 3, 0120777, "A"},
            }, false));
            IpaPayload.Symlinks symlinks = IpaPayload.readSymlinks(symlinkZip);
            Set<String> symlinkNames = symlinks.names();
            check(symlinkNames.size() == 2);
            check(symlinkNames.contains("Payload/Reader.app/Frameworks/Bar.framework/Bar"));
            check(symlinkNames.contains("./Payload/Reader.app/Frameworks/Bar.framework/Versions/Current"));
            check(!symlinkNames.contains("Payload/Reader.app/dos-mode"));
            check(!symlinks.nextIsSymlink("Payload/Reader.app/dos-mode"));
            check(symlinks.nextIsSymlink("Payload/Reader.app/Frameworks/Bar.framework/Bar"));
            check(symlinks.nextIsSymlink("./Payload/Reader.app/Frameworks/Bar.framework/Versions/Current"));

            // Mixed-type duplicate ZIP names track each occurrence in stream order.
            File dupZip = new File(home, "mixed-dups.ipa");
            write(dupZip, zipWithEntries(new Object[][]{
                    {"Payload/Reader.app/item", 3, 0120777, "Target"},
                    {"Payload/Reader.app/item", 3, 0100644, "regular-bytes"},
                    {"Payload/Reader.app/item2", 3, 0100644, "regular-first"},
                    {"Payload/Reader.app/item2", 3, 0120777, "Target"},
            }, false));
            IpaPayload.Symlinks dupLinks = IpaPayload.readSymlinks(dupZip);
            check(dupLinks.nextIsSymlink("Payload/Reader.app/item"));
            check(!dupLinks.nextIsSymlink("Payload/Reader.app/item"));
            check(!dupLinks.nextIsSymlink("Payload/Reader.app/item2"));
            check(dupLinks.nextIsSymlink("Payload/Reader.app/item2"));

            File zip64 = new File(home, "zip64.ipa");
            write(zip64, zipWithEntries(new Object[][]{
                    {"Payload/Reader.app/Link", 3, 0120777, "Target"},
            }, true));
            IpaPayload.Symlinks z64Links = IpaPayload.readSymlinks(zip64);
            check(z64Links.names().size() == 1 && z64Links.nextIsSymlink("Payload/Reader.app/Link"));

            File brokenZip = new File(home, "broken.ipa");
            write(brokenZip, "not a zip");
            check(IpaPayload.readSymlinks(brokenZip).isEmpty());
            check(IpaPayload.readSymlinks(new File(home, "does-not-exist.ipa")).isEmpty());

            // Symlink target containment within the owning .app bundle (not sibling Payload/ paths).
            File payloadRoot = new File(home, "links/Payload");
            File fwLink = new File(payloadRoot, "Reader.app/Frameworks/Bar.framework/Bar");
            File curLink = new File(payloadRoot, "Reader.app/Frameworks/Bar.framework/Versions/Current");
            File extLink = new File(payloadRoot, "Reader.app/PlugIns/Ext.appex/Frameworks");
            File appChildLink = new File(payloadRoot, "Reader.app/Link");
            File subLink = new File(payloadRoot, "Reader.app/Sub/Link");
            check(IpaPayload.symlinkTargetSafe(payloadRoot, fwLink, "Versions/Current/Bar"));
            check(IpaPayload.symlinkTargetSafe(payloadRoot, curLink, "A"));
            check(IpaPayload.symlinkTargetSafe(payloadRoot, extLink, "../../Frameworks"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, fwLink, null));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, fwLink, ""));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, fwLink, "a\0b"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, fwLink, "/etc/passwd"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, fwLink, "../../../../outside"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, appChildLink, "../Other.app/X"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, appChildLink, "../readme.txt"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, appChildLink, "."));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, subLink, ".."));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, appChildLink, ".."));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, new File(payloadRoot, "top"), "."));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, new File(home, "outside/Link"), "Target"));
            // A name before ".." can be another link: only the text of these stays in the .app.
            File deepLink = new File(payloadRoot, "Reader.app/a/b/c/Link");
            check(IpaPayload.symlinkTargetSafe(payloadRoot, deepLink, "../../x/y"));
            check(IpaPayload.symlinkTargetSafe(payloadRoot, deepLink, ".././../../x"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, deepLink, "up/../../x"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, deepLink, "./up//../x"));
            check(!IpaPayload.symlinkTargetSafe(payloadRoot, deepLink, "../../../../Reader.app/x"));

            // Extraction + container relocation: relative framework symlinks survive moving the .app.
            File relocZip = new File(home, "reloc.ipa");
            byte[] relocBytes = zipWithEntries(new Object[][]{
                    {"Payload/Reader.app/Frameworks/Bar.framework/Versions/A/Bar", 3, 0100755, "framework-bin"},
                    {"Payload/Reader.app/Frameworks/Bar.framework/Versions/Current", 3, 0120777, "A"},
                    {"Payload/Reader.app/Frameworks/Bar.framework/Bar", 3, 0120777, "Versions/Current/Bar"},
                    {"Payload/Reader.app/SiblingEscape", 3, 0120777, "../Other.app/Secret"},
            }, false);
            write(relocZip, relocBytes);
            File staging = new File(home, "reloc-staging");
            File relocPayload = new File(staging, "Payload");
            check(relocPayload.mkdirs());
            IpaPayload.Symlinks relocLinks = IpaPayload.readSymlinks(relocZip);
            Map<File, String> pending = new LinkedHashMap<>();
            try (ZipInputStream zin = new ZipInputStream(new ByteArrayInputStream(relocBytes))) {
                for (ZipEntry ze; (ze = zin.getNextEntry()) != null; ) {
                    boolean sym = relocLinks.nextIsSymlink(ze.getName());
                    File dst = new File(staging, ze.getName());
                    if (sym) {
                        ByteArrayOutputStream tb = new ByteArrayOutputStream();
                        byte[] b = new byte[256];
                        for (int n; (n = zin.read(b)) > 0; ) tb.write(b, 0, n);
                        String target = new String(tb.toByteArray(), StandardCharsets.UTF_8);
                        if (IpaPayload.symlinkTargetSafe(relocPayload, dst, target)) pending.put(dst, target);
                    } else if (!ze.isDirectory()) {
                        ByteArrayOutputStream fb = new ByteArrayOutputStream();
                        byte[] b = new byte[256];
                        for (int n; (n = zin.read(b)) > 0; ) fb.write(b, 0, n);
                        write(dst, fb.toByteArray());
                    }
                }
            }
            for (Map.Entry<File, String> pe : pending.entrySet()) {
                Path lp = pe.getKey().toPath();
                Files.createDirectories(lp.getParent());
                Files.createSymbolicLink(lp, lp.getFileSystem().getPath(pe.getValue()));
            }
            check(!Files.exists(new File(relocPayload, "Reader.app/SiblingEscape").toPath(),
                    LinkOption.NOFOLLOW_LINKS));
            File container = new File(home, "container");
            check(container.mkdirs());
            File movedApp = new File(container, "Reader.app");
            Files.move(new File(relocPayload, "Reader.app").toPath(), movedApp.toPath());
            byte[] resolved = Files.readAllBytes(new File(movedApp, "Frameworks/Bar.framework/Bar").toPath());
            check("framework-bin".equals(new String(resolved, StandardCharsets.UTF_8)));

            // check() must not follow symlinks for Payload/, the .app bundle, Info.plist, or the executable.
            File external = new File(home, "external");
            File externalApp = new File(external, "Reader.app");
            check(externalApp.mkdirs());
            File externalPlist = new File(externalApp, "Info.plist");
            File externalExe = new File(externalApp, "Reader");
            write(externalPlist, xml("com.example.reader", "Reader"));
            write(externalExe, "Mach-O");

            File symPayload = new File(home, "sym-payload");
            check(symPayload.mkdirs());
            Files.createSymbolicLink(new File(symPayload, "Payload").toPath(), external.toPath());
            check(IpaPayload.ONE_APP.equals(IpaPayload.check(symPayload)));

            File symApp = new File(home, "sym-app");
            check(new File(symApp, "Payload").mkdirs());
            Files.createSymbolicLink(new File(symApp, "Payload/Reader.app").toPath(), externalApp.toPath());
            check(IpaPayload.ONE_APP.equals(IpaPayload.check(symApp)));

            File symPlist = new File(home, "sym-plist");
            File symPlistApp = app(symPlist, "Reader.app");
            Files.createSymbolicLink(new File(symPlistApp, "Info.plist").toPath(), externalPlist.toPath());
            write(new File(symPlistApp, "Reader"), MACHO_ARM64);
            check(IpaPayload.BAD_INFO.equals(IpaPayload.check(symPlist)));

            File symExe = new File(home, "sym-exe");
            File symExeApp = app(symExe, "Reader.app");
            write(new File(symExeApp, "Info.plist"), xml("com.example.reader", "Reader"));
            Files.createSymbolicLink(new File(symExeApp, "Reader").toPath(), externalExe.toPath());
            check(IpaPayload.NO_EXECUTABLE.equals(IpaPayload.check(symExe)));

            check(IpaPayload.check(null).equals(IpaPayload.ONE_APP));
            check(IpaPayload.readBounded(externalPlist.toPath(), 16) == null);
            check(IpaPayload.readBounded(externalExe.toPath(), 6).length == 6);
            check(IpaPayload.readBounded(new File(symExeApp, "Reader").toPath(), 1024) == null);

            // Standard predefined XML entities still decode; an entity expansion bomb is refused or ignored.
            File ampAppStaging = new File(home, "amp-xml");
            File ampApp = app(ampAppStaging, "Reader.app");
            write(new File(ampApp, "Info.plist"), xml("com.example.a&amp;b", "Reader"));
            write(new File(ampApp, "Reader"), MACHO_ARM64);
            check(IpaPayload.check(ampAppStaging) == null);

            File bombStaging = new File(home, "bomb-xml");
            File bombApp = app(bombStaging, "Reader.app");
            write(new File(bombApp, "Info.plist"),
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    + "<!DOCTYPE plist [\n"
                    + "<!ENTITY a \"aaaaaaaaaa\">\n"
                    + "<!ENTITY b \"&a;&a;&a;&a;&a;&a;&a;&a;&a;&a;\">\n"
                    + "<!ENTITY c \"&b;&b;&b;&b;&b;&b;&b;&b;&b;&b;\">\n"
                    + "<!ENTITY d \"&c;&c;&c;&c;&c;&c;&c;&c;&c;&c;\">\n"
                    + "<!ENTITY e \"&d;&d;&d;&d;&d;&d;&d;&d;&d;&d;\">\n"
                    + "<!ENTITY f \"&e;&e;&e;&e;&e;&e;&e;&e;&e;&e;\">\n"
                    + "]>\n"
                    + "<plist version=\"1.0\"><dict>"
                    + "<key>CFBundleIdentifier</key><string>&f;</string>"
                    + "<key>CFBundleExecutable</key><string>Reader</string>"
                    + "</dict></plist>\n");
            write(new File(bombApp, "Reader"), MACHO_ARM64);
            String bombResult = IpaPayload.check(bombStaging);
            check(IpaPayload.BAD_INFO.equals(bombResult) || IpaPayload.NO_NAMES.equals(bombResult));

            // What the daemon refuses of the executable itself: it is read here, before the copy.
            File shortExe = new File(home, "short-executable");
            app = app(shortExe, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), "Mach-O");
            check(IpaPayload.NO_EXECUTABLE.equals(IpaPayload.check(shortExe)));
            File x86 = new File(home, "x86-executable");
            app = app(x86, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), macho(CPU_X86_64));
            check(IpaPayload.NO_ARM64.equals(IpaPayload.check(x86)));
            File encrypted = new File(home, "encrypted");
            app = app(encrypted, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), macho(CPU_ARM64, encryption(1)));
            check(IpaPayload.ENCRYPTED.equals(IpaPayload.check(encrypted)));
            File decrypted = new File(home, "decrypted");
            app = app(decrypted, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), macho(CPU_ARM64, encryption(0)));
            check(IpaPayload.check(decrypted) == null);
            // The arm64 half of a fat binary is the one a device runs, wherever it starts.
            File fat = new File(home, "fat");
            app = app(fat, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), fat(new int[]{CPU_X86_64, CPU_ARM64},
                    new byte[][]{macho(CPU_X86_64), macho(CPU_ARM64, encryption(1))}));
            check(IpaPayload.ENCRYPTED.equals(IpaPayload.check(fat)));
            File fatPlain = new File(home, "fat-not-encrypted");
            app = app(fatPlain, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            write(new File(app, "Reader"), fat(new int[]{CPU_X86_64, CPU_ARM64},
                    new byte[][]{macho(CPU_X86_64), macho(CPU_ARM64)}));
            check(IpaPayload.check(fatPlain) == null);
            File cutShort = new File(home, "cut-commands");
            app = app(cutShort, "Reader.app");
            write(new File(app, "Info.plist"), xml("com.example.reader", "Reader"));
            byte[] whole = macho(CPU_ARM64, encryption(1));
            write(new File(app, "Reader"), java.util.Arrays.copyOf(whole, whole.length - 8));
            check(IpaPayload.CUT_SHORT.equals(IpaPayload.check(cutShort)));

            System.out.println("IpaPayloadTest passed: XML and binary Info.plist, truncation, missing app and executable, "
                    + "the executable's code and encryption, symlinks");
        } finally {
            delete(home);
        }
    }

    static void delete(File f) {
        File[] children = f.listFiles();
        if (children != null) for (File child : children) delete(child);
        f.delete();
    }

    /** Builds a stored ZIP (or ZIP64 EOCD) central directory with configurable creator OS and mode. */
    static byte[] zipWithEntries(Object[][] entries, boolean zip64) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        ByteArrayOutputStream cd = new ByteArrayOutputStream();
        for (Object[] spec : entries) {
            String name = (String) spec[0];
            int os = (Integer) spec[1];
            int mode = (Integer) spec[2];
            byte[] data = ((String) spec[3]).getBytes(StandardCharsets.UTF_8);
            byte[] nameBytes = name.getBytes(StandardCharsets.UTF_8);
            CRC32 crc = new CRC32();
            crc.update(data);
            long crcVal = crc.getValue();
            int localOffset = out.size();

            // Local file header (30 bytes) + name + data
            put32(out, 0x04034b50L);
            put16(out, 20);
            put16(out, 0x0800);
            put16(out, 0);
            put16(out, 0);
            put16(out, 0);
            put32(out, crcVal);
            put32(out, data.length);
            put32(out, data.length);
            put16(out, nameBytes.length);
            put16(out, 0);
            out.write(nameBytes);
            out.write(data);

            // Central directory header (46 bytes) + name
            put32(cd, 0x02014b50L);
            put16(cd, (os << 8) | 20);
            put16(cd, 20);
            put16(cd, 0x0800);
            put16(cd, 0);
            put16(cd, 0);
            put16(cd, 0);
            put32(cd, crcVal);
            put32(cd, data.length);
            put32(cd, data.length);
            put16(cd, nameBytes.length);
            put16(cd, 0);
            put16(cd, 0);
            put16(cd, 0);
            put16(cd, 0);
            put32(cd, ((long) mode) << 16);
            put32(cd, localOffset);
            cd.write(nameBytes);
        }

        int cdOffset = out.size();
        byte[] cdBytes = cd.toByteArray();
        out.write(cdBytes);

        if (zip64) {
            int z64Offset = out.size();
            put32(out, 0x06064b50L);
            put64(out, 44);
            put16(out, 45);
            put16(out, 45);
            put32(out, 0);
            put32(out, 0);
            put64(out, entries.length);
            put64(out, entries.length);
            put64(out, cdBytes.length);
            put64(out, cdOffset);

            put32(out, 0x07064b50L);
            put32(out, 0);
            put64(out, z64Offset);
            put32(out, 1);
        }

        put32(out, 0x06054b50L);
        put16(out, 0);
        put16(out, 0);
        put16(out, zip64 ? 0xffff : entries.length);
        put16(out, zip64 ? 0xffff : entries.length);
        put32(out, zip64 ? 0xffffffffL : cdBytes.length);
        put32(out, zip64 ? 0xffffffffL : cdOffset);
        put16(out, 0);
        return out.toByteArray();
    }

    private static void put16(ByteArrayOutputStream out, int v) {
        out.write(v & 0xff);
        out.write((v >>> 8) & 0xff);
    }

    private static void put32(ByteArrayOutputStream out, long v) {
        for (int i = 0; i < 4; i++) out.write((int) ((v >>> (i * 8)) & 0xff));
    }

    private static byte[] binaryUtf16(String bundle, String exe) {
        ByteArrayOutputStream objects = new ByteArrayOutputStream();
        java.util.List<Integer> offsets = new java.util.ArrayList<>();
        offsets.add(objects.size());
        objects.write(0xd2);  // 2 entries: keys (1, 2), values (3, 4)
        objects.write(1); objects.write(2); objects.write(3); objects.write(4);
        offsets.add(objects.size());
        ascii(objects, "CFBundleIdentifier");
        offsets.add(objects.size());
        ascii(objects, "CFBundleExecutable");
        offsets.add(objects.size());
        utf16(objects, bundle);
        offsets.add(objects.size());
        utf16(objects, exe);
        byte[] body = objects.toByteArray();
        int table = 8 + body.length;
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(new byte[]{'b', 'p', 'l', 'i', 's', 't', '0', '0'}, 0, 8);
        out.write(body, 0, body.length);
        for (int off : offsets) out.write(off + 8);
        for (int i = 0; i < 6; i++) out.write(0);
        out.write(1); out.write(1);
        put64be(out, offsets.size());
        put64be(out, 0);
        put64be(out, table);
        return out.toByteArray();
    }

    private static byte[] binaryUtf16Overflow() {
        ByteArrayOutputStream objs = new ByteArrayOutputStream();
        java.util.List<Integer> offsets = new java.util.ArrayList<>();
        offsets.add(objs.size());
        objs.write(0xd1); objs.write(1); objs.write(2);
        offsets.add(objs.size());
        ascii(objs, "CFBundleIdentifier");
        offsets.add(objs.size());
        objs.write(0x6f);
        objs.write(0x13);  // 8-byte int count
        put64be(objs, 0x4000000000000001L);
        objs.write(0x00); objs.write('x');
        byte[] body = objs.toByteArray();
        int table = 8 + body.length;
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(new byte[]{'b', 'p', 'l', 'i', 's', 't', '0', '0'}, 0, 8);
        out.write(body, 0, body.length);
        for (int off : offsets) out.write(off + 8);
        for (int i = 0; i < 6; i++) out.write(0);
        out.write(1); out.write(1);
        put64be(out, offsets.size());
        put64be(out, 0);
        put64be(out, table);
        return out.toByteArray();
    }

    private static byte[] binaryDictSpill() {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(new byte[]{'b', 'p', 'l', 'i', 's', 't', '0', '0'}, 0, 8);
        // Object 0 at offset 8: dict with 2 entries (needs 4 ref bytes -> offsets 9..12),
        // but table starts at offset 10 so refs spill into the offset table before trailer.
        out.write(0xd2);
        out.write(0);
        int table = out.size();  // 10
        out.write(8);            // offset[0] = 8
        out.write(0);            // pad
        out.write(0);
        for (int i = 0; i < 6; i++) out.write(0);
        out.write(1); out.write(1);
        put64be(out, 1);
        put64be(out, 0);
        put64be(out, table);
        return out.toByteArray();
    }

    private static void utf16(ByteArrayOutputStream out, String s) {
        byte[] data = s.getBytes(StandardCharsets.UTF_16BE);
        if (s.length() < 15) {
            out.write(0x60 | s.length());
        } else {
            out.write(0x6f);
            out.write(0x10);
            out.write(s.length());
        }
        out.write(data, 0, data.length);
    }

    private static void put64be(ByteArrayOutputStream out, long v) {
        for (int i = 56; i >= 0; i -= 8) out.write((int) ((v >>> i) & 0xff));
    }

    private static void put64(ByteArrayOutputStream out, long v) {
        for (int i = 0; i < 8; i++) out.write((int) ((v >>> (i * 8)) & 0xff));
    }
}
