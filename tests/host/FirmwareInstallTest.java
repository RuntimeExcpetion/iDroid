// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

/**
 * FirmwareInstall against small stand-ins for Android (firmware-stubs) and a program in fwprep's
 * place that ends as tools/fwprep/install.go does: the root is made, and without -keep the
 * images go. The download must be there until the root is, or it has to be downloaded again.
 */
public final class FirmwareInstallTest {
    private static final String[] IMAGES = {"app.dmg", "os.dmg.aea", "system.dmg.aea", "system.dmg.aea.key"};
    private static final String FWPREP = "#!/bin/sh\nkeep=\nwhile [ $# -gt 0 ]; do case \"$1\" in\n"
            + "-firmware) f=$2; shift ;; -root) r=$2; shift ;; -keep) keep=1 ;; esac; shift; done\n"
            + "echo step system; mkdir -p \"$r/sbin\"; echo x > \"$r/sbin/launchd\"\n"
            + "[ -n \"$keep\" ] || rm -f \"$f\"/*.dmg \"$f\"/*.aea \"$f\"/*.key\necho step done\n";

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static boolean images(Path home, boolean there) {
        for (String image : IMAGES) if (Files.exists(home.resolve("firmware").resolve(image)) != there) return false;
        return true;
    }

    private static File firmware(Context c) {
        return new File(c.files, "firmware");
    }

    private static Context fresh(Path dir, String name) throws IOException {
        Path home = dir.resolve(name), libs = dir.resolve("libs");
        Files.createDirectories(home.resolve("firmware"));
        Files.createDirectories(libs);
        for (String image : IMAGES) Files.write(home.resolve("firmware").resolve(image), new byte[] {42});
        Files.write(home.resolve("firmware/tree.im4p"), new byte[] {42});
        Path program = libs.resolve("libfwprep.so");
        Files.write(program, FWPREP.getBytes(StandardCharsets.UTF_8));
        check(program.toFile().setExecutable(true), "executable");
        return new Context(home.toFile(), libs.toFile());
    }

    public static void main(String[] args) throws IOException {
        Path dir = Files.createTempDirectory("firmware-install-test");
        try {
            Context c = fresh(dir, "done");
            Path home = c.files.toPath();
            boolean[] kept = new boolean[1];
            AndroidFolder.before = () -> kept[0] = images(home, true);
            check(new FirmwareInstall(c).run(), "install: " + FirmwareInstall.status.error);
            check(kept[0], "the images went before the root was in place");
            check(Files.exists(home.resolve("root/sbin/launchd")), "no root");
            check(images(home, false), "images left after the install");
            check(Files.exists(home.resolve("firmware/tree.im4p")), "the device tree went");

            check(!FirmwareInstall.cleanupPending(firmware(c)), "a finished cleanup is still pending");

            // An image stays behind, as when the app ends in the cleanup: the next boot goes on with it.
            Context cut = fresh(dir, "cut");
            Path left = cut.files.toPath().resolve("firmware/os.dmg.aea"), inside = left.resolve("x");
            AndroidFolder.before = () -> {
                try {
                    Files.delete(left);
                    Files.createDirectory(left);
                    Files.createFile(inside);
                } catch (IOException e) { throw new AssertionError(e); }
            };
            check(new FirmwareInstall(cut).run(), "install: " + FirmwareInstall.status.error);
            check(Files.exists(left) && FirmwareInstall.cleanupPending(firmware(cut)), "the cleanup is not to be finished");
            Files.delete(inside);
            // The app is another device by then, with a download of its own.
            Path pad = fresh(dir, "cut/ipad").files.toPath();
            Device.current = Device.PAD;
            FirmwareInstall.finishCleanup(Device.PHONE, firmware(cut));
            Device.current = Device.PHONE;
            check(images(cut.files.toPath(), false) && !FirmwareInstall.cleanupPending(firmware(cut)), "the cleanup did not finish");
            check(images(pad, true), "the cleanup took another device's download");
            check(Files.exists(cut.files.toPath().resolve("firmware/tree.im4p")), "the device tree went in the cleanup");

            // Images no install was done with are not the cleanup's.
            Context fresh = fresh(dir, "download");
            FirmwareInstall.finishCleanup(Device.PHONE, firmware(fresh));
            check(images(fresh.files.toPath(), true), "a download went without an install");

            // The finished root cannot take its place: the next attempt still has the download.
            Context failing = fresh(dir, "failed");
            AndroidFolder.before = () -> FirmwareInstall.deleteTree(new File(failing.files, "root.new"));
            check(!new FirmwareInstall(failing).run(), "installed without a root");
            check(images(failing.files.toPath(), true), "a failed install lost the download");
            System.out.println("FirmwareInstallTest passed");
        } finally {
            FirmwareInstall.deleteTree(dir.toFile());
        }
    }
}
