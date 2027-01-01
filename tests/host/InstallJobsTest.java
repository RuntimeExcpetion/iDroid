// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

public final class InstallJobsTest {
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    static void write(File f, String data) throws IOException {
        Files.createDirectories(f.getParentFile().toPath());
        Files.write(f.toPath(), data.getBytes(StandardCharsets.UTF_8));
    }

    static void shares(File home) throws IOException {
        InstallJobs store = new InstallJobs(home);
        String uuid = java.util.UUID.randomUUID().toString();
        String key = "install-" + uuid;
        String name = String.join("", java.util.Collections.nCopies(80, "包")) + ".TIPA";
        File preview = new File(store.shares, java.util.UUID.randomUUID() + ".part");
        File legacyPreview = new File(store.shares, java.util.UUID.randomUUID() + ".part");
        write(new File(preview, name), "preview");
        write(legacyPreview, "old");
        write(new File(new File(store.shares, key), name), "confirmed");
        store.discardPreviews();
        check(!preview.exists() && !legacyPreview.exists());

        // Malformed share keys with path separators or NUL must never escape shares/pending-shares.
        InstallJobs badStore = new InstallJobs(new File(home, "bad-keys-home"));
        File outside = new File(badStore.shares.getParentFile(), "outside.txt");
        write(outside, "keep");
        check(new File(badStore.shares, "install-" + uuid + "-").mkdirs());
        File nested = new File(badStore.shares, "install-" + uuid + "-sub/file.ipa");
        write(nested, "nested");
        File backslash = new File(badStore.shares, "install-" + uuid + "-..\\outside.txt");
        write(backslash, "bs");
        for (String bad : new String[]{
                null,
                "install-" + uuid + "-/../../outside.txt",
                "install-" + uuid + "-..\\outside.txt",
                "install-" + uuid + "-sub/file.ipa",
                "install-" + uuid + "-bad\0name.ipa",
        }) {
            check(badStore.claimShare(bad) == null);
        }
        check(outside.isFile() && nested.isFile() && backslash.isFile());

        // Symlinked pending-shares must be rejected rather than redirecting moves/deletes outside home.
        File linkHome = new File(home, "symlink-home");
        File outsidePending = new File(home, "outside-pending");
        check(outsidePending.mkdirs());
        InstallJobs linkStore = new InstallJobs(linkHome);
        check(linkStore.shares.mkdirs());
        Files.createSymbolicLink(linkStore.pendingShares.toPath(), outsidePending.toPath());
        boolean threwSymlink = false;
        try {
            linkStore.claimShare(key);
        } catch (IOException expected) {
            threwSymlink = expected.getMessage() != null && expected.getMessage().contains("real directory");
        }
        check(threwSymlink);

        check(store.claimShare(key).isFile());
        store = new InstallJobs(home); // killed before the first job write
        File file = store.claimShare(key);
        InstallJobs.Job job = store.resumeShare(key, file);
        check(job.name.equals(name) && job.id.endsWith(uuid));
        store.save(job, "unpacking", "");
        File partial = new File(store.inbox, job.id + ".part");
        write(new File(partial, "partial"), "x");
        store = new InstallJobs(home);
        store.recover();
        check(store.resumeShare(key, store.claimShare(key)).id.equals(job.id) && !partial.exists());
        store.save(job, "waiting", "");
        check(new File(store.inbox, job.id).mkdir());
        check(store.resumeShare(key, file) == null); // already published
        String old = "install-" + java.util.UUID.randomUUID() + "-Old.ipa";
        write(new File(store.shares, old), "old");
        InstallJobs.Job legacy = store.resumeShare(old, store.claimShare(old));
        check(legacy.name.equals("Old.ipa"));

        // Android stopped before removing the claimed sources. The guest finished the first job.
        File receipt = new File(store.inbox, ".results/" + job.id);
        write(receipt, "installed\ndev.example.reader");
        check(new File(store.inbox, job.id).delete());
        store.fail(legacy, null, "bad ZIP");
        for (int i = 0; i < 33; i++)
            store.fail(new InstallJobs.Job(InstallJobs.newId(), "newer.ipa"), null, "bad ZIP");

        // A regular file makes list() fail even when the test process can bypass permissions.
        File saved = new File(home, "saved-shares");
        Files.move(store.pendingShares.toPath(), saved.toPath());
        write(store.pendingShares, "unavailable");
        store.recover();
        check(receipt.isFile() && store.list().size() == 35);
        Files.delete(store.pendingShares.toPath());
        Files.move(saved.toPath(), store.pendingShares.toPath());

        // Recovery can trim history before GuestShare scans pending-shares on the next boot.
        store = new InstallJobs(home);
        store.recover();
        check(store.resumeShare(key, store.claimShare(key)) == null);
        check(store.resumeShare(old, store.claimShare(old)) == null);
        check(receipt.isFile() && store.list().size() == 34);
        InstallJobs.deletePart(new File(store.pendingShares, key));
        InstallJobs.deletePart(new File(store.pendingShares, old));
        store.recover();
        check(!receipt.exists() && store.list().size() == 32);
    }

    static void retryShare(File home, boolean recover) throws IOException {
        InstallJobs store = new InstallJobs(home);
        String key = "install-" + java.util.UUID.randomUUID();
        write(new File(store.shares, key + "/Reader.ipa"), "source");
        File file = store.claimShare(key);
        InstallJobs.Job job = store.resumeShare(key, file);
        store.save(job, "waiting", "");
        // Without staging, waiting could be a retired guest job with a missing receipt.
        check(store.resumeShare(key, file) == null);
        File part = new File(store.inbox, job.id + ".part");
        Files.createDirectories(store.inbox.toPath());
        Files.createSymbolicLink(part.toPath(), file.getParentFile().toPath());
        store.recover();
        check(store.resumeShare(key, file) == null && file.isFile());
        Files.delete(part.toPath());

        File data = new File(part, "Payload/data");
        write(data, "unpublished");
        Files.createSymbolicLink(new File(part, "Payload/link").toPath(), file.getParentFile().toPath());
        File published = new File(store.inbox, job.id);
        check(published.mkdir());
        store.recover();
        check(store.resumeShare(key, file) == null && data.isFile());
        Files.delete(published.toPath());

        File blocked = new File(home, "root/private/var/idroid/install-jobs/" + job.id + ".tmp");
        write(new File(blocked, "busy"), "block status replacement");
        for (int attempt = 0; attempt < 2; attempt++) {
            store = new InstallJobs(home);
            try {
                if (recover) store.recover();
                else store.resumeShare(key, file);
                throw new AssertionError("expected a failed status write");
            } catch (IOException expected) { }
            check(part.isDirectory() && part.list().length == 0);
            check(store.list().get(0).stage.equals("waiting"));
            check(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8).equals("source"));
        }
        InstallJobs.deletePart(blocked);

        store = new InstallJobs(home);
        if (recover) store.recover();
        InstallJobs.Job retry = store.resumeShare(key, store.claimShare(key));
        check(retry != null && retry.id.equals(job.id) && file.isFile());
        check(store.list().get(0).stage.equals("interrupted") && !part.exists());
        store.save(retry, "queued", "");
        check(!part.exists() && store.list().size() == 1);
    }

    static void clipboard(File home) throws IOException {
        File apps = new File(home, "apps").getCanonicalFile();
        File selected = new File(home, "selection");
        String clip = java.util.UUID.randomUUID().toString().toUpperCase(java.util.Locale.ROOT);
        String assistant = java.util.UUID.randomUUID().toString();
        String metadata = ".com.apple.mobile_container_manager.metadata.plist";
        write(new File(new File(apps, clip), metadata), "dev.idroid.clip");
        write(new File(new File(apps, assistant), metadata), "dev.idroid.install");
        check(InstallJobs.clipboardCache(apps, selected) == null);
        // Old Clip before migration; Assistant after migration even if the old pipes survive.
        write(selected, "dev.idroid.clip\n" + clip);
        check(InstallJobs.clipboardCache(apps, selected).equals(new File(apps, clip + "/Library/Caches")));
        write(selected, "dev.idroid.install\n" + assistant);
        check(InstallJobs.clipboardCache(apps, selected).equals(new File(apps, assistant + "/Library/Caches")));
        write(selected, "dev.idroid.install\n" + clip);
        check(InstallJobs.clipboardCache(apps, selected) == null);
    }

    static void helper(File home) throws IOException {
        String[] parts = {"Info.plist", "Install", "PlugIns/Share.appex/Info.plist", "PlugIns/Share.appex/Share",
                "PlugIns/Folder.appex/Info.plist", "PlugIns/Folder.appex/Folder"};
        for (int omit = -1; omit < parts.length; omit++) {
            File apk = new File(home, "helper.zip");
            try (java.util.zip.ZipOutputStream out = new java.util.zip.ZipOutputStream(Files.newOutputStream(apk.toPath()))) {
                for (int i = 0; i < parts.length; i++) if (i != omit) {
                    out.putNextEntry(new java.util.zip.ZipEntry(InstallJobs.HELPER + parts[i]));
                    out.write(1);
                    out.closeEntry();
                }
            }
            try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apk)) {
                check(InstallJobs.bundledHelper(zip) == (omit == -1));
            }
        }
    }

    static void metadata(File staging) throws IOException {
        String info = "Payload/Reader.app/Info.plist";
        check(InstallJobs.payloadFile(staging, "././" + info).equals(InstallJobs.payloadFile(staging, info)));
        check(InstallJobs.payloadFile(staging, "./Payload/") == null);
        check(InstallJobs.payloadFile(staging, "../" + info) == null);
        check(InstallJobs.payloadFile(staging, "/" + info) == null);
        for (String second : new String[]{info, "./" + info, "Payload/Other.app/Info.plist"}) {
            InstallJobs.Payload payload = new InstallJobs.Payload();
            payload.entry(staging, info);
            payload.entry(staging, "Payload/Reader.app/PlugIns/Share.appex/Info.plist");
            try {
                payload.entry(staging, second);
                throw new AssertionError("accepted a second application plist");
            } catch (IOException expected) { }
        }
    }

    private static void handoff(File home) {
        InstallJobs store = new InstallJobs(home);
        String id = InstallJobs.newId();
        File pending = new File(store.inbox, id);
        File claim = new File(home, "root/private/var/mobile/Library/iDroidInstallTransactions/" + id);
        check(!store.guestBusy());
        check(pending.mkdirs() && store.guestBusy());
        check(claim.mkdirs() && pending.renameTo(new File(claim, "input")));
        check(store.guestBusy());
        InstallJobs.deletePart(claim);
        check(!store.guestBusy());
    }

    public static void main(String[] args) throws Exception {
        File home = Files.createTempDirectory("ipa-job-test").toFile();
        try {
            handoff(new File(home, "handoff"));
            clipboard(home);
            helper(home);
            metadata(new File(home, "metadata"));
            shares(new File(home, "shares"));
            retryShare(new File(home, "recover"), true);
            retryShare(new File(home, "resume"), false);
            InstallJobs store = new InstallJobs(home);
            File staged = new File(store.inbox, "malformed.part");
            check(InstallJobs.payloadFile(staged, "iTunesMetadata.plist") == null);
            check(InstallJobs.payloadFile(staged, "Payload/Reader.app/Info.plist")
                    .equals(new File(staged, "Payload/Reader.app/Info.plist").getCanonicalFile()));
            for (String name : new String[]{"Payload/../.phase", "Payload/../Payload2/data", "Payload/../../other",
                    "./Payload/../.phase"}) {
                try {
                    InstallJobs.payloadFile(staged, name);
                    throw new AssertionError(name);
                } catch (IOException expected) { }
            }
            InstallJobs.Job large = new InstallJobs.Job(InstallJobs.newId(), "large.ipa");
            File failed = new File(store.inbox, large.id + ".part");
            write(new File(failed, "Payload/App.app/partial"), "partial");
            File badStatus = new File(home, "root/private/var/idroid/install-jobs/" + large.id + ".tmp");
            write(new File(badStatus, "busy"), "simulate unavailable status");
            try {
                store.fail(large, failed, "out of space");
                throw new AssertionError("expected a failed write");
            } catch (IOException expected) {
                check(!failed.exists());
            }
            InstallJobs.deletePart(badStatus);
            java.util.UUID request = java.util.UUID.randomUUID();
            String first = InstallJobs.newId(), second = InstallJobs.newId(request);
            check(second.endsWith("-" + request));
            check(first.compareTo(second) < 0);
            InstallJobs.Job a = new InstallJobs.Job(first, "更新\nReader.ipa");
            InstallJobs.Job b = new InstallJobs.Job(second, "Reader.ipa");
            File source = new File(home, "Download/Reader.ipa");
            File part = new File(store.inbox, first + ".part");
            File pending = new File(store.inbox, second);
            File claim = new File(home, "root/private/var/mobile/Library/iDroidInstallTransactions/" + second);
            File rollback = new File(claim, ".previous/Info.plist");
            File receipt = new File(store.inbox, ".results/" + second);
            write(source, "original");
            write(new File(part, "Payload/tmp"), "partial");
            write(new File(pending, "Payload/Reader.app/Info.plist"), "app");
            a.bytes = 32768;
            store.save(a, "unpacking", "");
            store.save(b, "waiting", "");
            File legacy = new File(store.inbox, "20250101-123456-888.part");
            check(legacy.mkdirs() && legacy.setLastModified(10000));
            // A bundled Clip copy has no IPA history record. Only an abandoned part expires.
            File clipPart = new File(store.inbox, InstallJobs.newId() + ".part");
            File clip = new File(store.inbox, InstallJobs.newId());
            for (File dir : new File[]{clipPart, clip}) {
                write(new File(dir, "Payload/Clip.app/Clip"), "helper");
                check(dir.setLastModified(10000));
            }
            File unrelated = new File(store.inbox, "other.part");
            check(unrelated.mkdirs() && unrelated.setLastModified(10000));
            // Emulate another process reopening the host while iOS is still offline.
            store = new InstallJobs(home);
            store.recover();
            check(!part.exists() && !legacy.exists() && unrelated.exists() && pending.exists());
            check(!clipPart.exists() && new File(clip, "Payload/Clip.app/Clip").isFile());
            check(store.list().size() == 2);
            InstallJobs pad = new InstallJobs(new File(home, "pad"));
            pad.save(new InstallJobs.Job(second, "Tablet.ipa"), "queued", "");
            pad.recover();
            check(pad.list().size() == 1 && pad.list().get(0).stage.equals("interrupted"));
            check(store.list().get(0).stage.equals("waiting"));
            check(store.list().get(1).stage.equals("interrupted"));
            check(store.list().get(1).bytes == 32768 && store.list().get(1).name.equals("更新 Reader.ipa"));
            File phase = new File(pending, ".phase");
            write(phase, "restoring");
            check(store.list().get(0).stage.equals("waiting"));
            write(phase, "installed");
            check(store.list().get(0).stage.equals("waiting"));
            // The daemon moves the entire input out of the inbox before its first receipt.
            check(claim.mkdirs() && pending.renameTo(new File(claim, "input")));
            store.recover();
            check(store.list().get(0).stage.equals("waiting"));
            write(rollback, "keep");
            for (String stage : new String[]{"checking","moving","registering","restoring","recovery","restored"}) {
                write(receipt, stage + "\nmessage");
                InstallJobs.Job updated = store.list().get(0);
                check(updated.id.equals(second) && updated.stage.equals(stage) && updated.detail.equals("message"));
                check(updated.finished() == stage.equals("restored"));
                check(store.list().get(1).stage.equals("interrupted"));
            }
            write(receipt, "installed\ndev.example.reader");
            InstallJobs.Job installed = store.list().get(0);
            check(installed.finished() && installed.id.equals(second)
                    && installed.stage.equals("installed") && installed.detail.equals("dev.example.reader"));
            InstallJobs.Job noResult = new InstallJobs.Job(InstallJobs.newId(), "missing.ipa");
            store.save(noResult, "waiting", "");
            check(store.list().get(0).stage.equals("unknown"));
            for (int i = 0; i < 35; i++) {
                InstallJobs.Job job = new InstallJobs.Job(InstallJobs.newId(), "test.ipa");
                store.save(job, "unpack_failed", "bad ZIP");
            }
            store.recover();
            check(rollback.exists() && receipt.exists() && source.exists());
            check(store.list().size() == 33);
            // Only the daemon retires a transaction. Its receipt survives until the next trim.
            InstallJobs.deletePart(claim);
            check(store.list().get(32).stage.equals("installed"));
            store.recover();
            check(store.list().size() == 32 && !receipt.exists());
            check(new String(Files.readAllBytes(source.toPath()), StandardCharsets.UTF_8).equals("original"));
            // Symlinked directories, NUL payload names, and oversized clipboard metadata.
            File hardHome = new File(home, "hardening");
            File outside = new File(hardHome, "outside");
            check(outside.mkdirs());
            File victimPart = new File(outside, java.util.UUID.randomUUID() + ".part");
            write(victimPart, "keep-preview");
            InstallJobs hard = new InstallJobs(new File(hardHome, "home"));
            check(hard.shares.getParentFile().mkdirs());
            Files.createSymbolicLink(hard.shares.toPath(), outside.toPath());
            hard.discardPreviews();
            check(victimPart.isFile());

            check(hard.inbox.mkdirs());
            File symEntry = new File(hard.inbox, InstallJobs.newId());
            Files.createSymbolicLink(symEntry.toPath(), outside.toPath());
            check(!hard.guestBusy());

            File badJobsHome = new File(hardHome, "bad-jobs");
            InstallJobs badJobs = new InstallJobs(badJobsHome);
            File badJobsParent = new File(badJobsHome, "root/private/var/idroid");
            check(badJobsParent.mkdirs());
            Files.createSymbolicLink(new File(badJobsParent, "install-jobs").toPath(), outside.toPath());
            boolean saveRejected = false;
            try {
                badJobs.save(new InstallJobs.Job(InstallJobs.newId(), "a.ipa"), "queued", "");
            } catch (IOException expected) {
                saveRejected = true;
            }
            check(saveRejected);

            boolean emptyTmpRejected = false;
            InstallJobs emptyTmpStore = new InstallJobs(new File(hardHome, "empty-tmp"));
            InstallJobs.Job emptyTmpJob = new InstallJobs.Job(InstallJobs.newId(), "a.ipa");
            File emptyTmp = new File(emptyTmpStore.home,
                    "root/private/var/idroid/install-jobs/" + emptyTmpJob.id + ".tmp");
            check(emptyTmp.mkdirs());
            try {
                emptyTmpStore.save(emptyTmpJob, "queued", "");
            } catch (IOException expected) {
                emptyTmpRejected = true;
            }
            check(emptyTmpRejected && emptyTmp.isDirectory());

            File clipApps = new File(hardHome, "apps").getCanonicalFile();
            String bigUuid = java.util.UUID.randomUUID().toString();
            String metaName = ".com.apple.mobile_container_manager.metadata.plist";
            File bigMeta = new File(new File(clipApps, bigUuid), metaName);
            Files.createDirectories(bigMeta.getParentFile().toPath());
            byte[] oversized = new byte[65537];
            byte[] tag = "dev.idroid.clip".getBytes(StandardCharsets.ISO_8859_1);
            System.arraycopy(tag, 0, oversized, 0, tag.length);
            Files.write(bigMeta.toPath(), oversized);
            File bigSel = new File(hardHome, "big-sel");
            write(bigSel, "dev.idroid.clip\n" + bigUuid);
            check(InstallJobs.clipboardCache(clipApps, bigSel) == null);

            String symUuid = java.util.UUID.randomUUID().toString();
            File symContainer = new File(clipApps, symUuid);
            check(symContainer.mkdirs());
            File outsideMeta = new File(outside, "meta.plist");
            write(outsideMeta, "dev.idroid.clip");
            Files.createSymbolicLink(new File(symContainer, metaName).toPath(), outsideMeta.toPath());
            File symSel = new File(hardHome, "sym-sel");
            write(symSel, "dev.idroid.clip\n" + symUuid);
            check(InstallJobs.clipboardCache(clipApps, symSel) == null);

            File nulStage = new File(hardHome, "nul-stage");
            boolean nulRejected = false;
            try {
                InstallJobs.payloadFile(nulStage, "Payload/App.app/bad\0name");
            } catch (IOException expected) {
                nulRejected = true;
            }
            check(nulRejected);

            // Symlinked .results must not spoof an installed receipt for a waiting job.
            File resHome = new File(hardHome, "results-sym");
            InstallJobs resStore = new InstallJobs(resHome);
            InstallJobs.Job waitingJob = new InstallJobs.Job(InstallJobs.newId(), "app.ipa");
            resStore.save(waitingJob, "waiting", "");
            check(new File(resStore.inbox, waitingJob.id).mkdirs());
            File fakeResults = new File(hardHome, "fake-results");
            write(new File(fakeResults, waitingJob.id), "installed\ndev.example.spoof");
            Files.createSymbolicLink(new File(resStore.inbox, ".results").toPath(), fakeResults.toPath());
            check(resStore.list().get(0).stage.equals("waiting"));

            // recover() must not delete receipts through a symlinked .results directory.
            InstallJobs.Job oldFinished = new InstallJobs.Job(
                    "20200101-000000-000-00000000-0000-0000-0000-000000000000", "old.ipa");
            resStore.fail(oldFinished, null, "bad ZIP");
            File oldJobRecord = new File(resHome, "root/private/var/idroid/install-jobs/" + oldFinished.id);
            check(oldJobRecord.isFile());
            File victimReceipt = new File(fakeResults, oldFinished.id);
            write(victimReceipt, "installed\ndev.example.keep");
            for (int i = 0; i < 33; i++)
                resStore.fail(new InstallJobs.Job(InstallJobs.newId(), "newer.ipa"), null, "bad ZIP");
            resStore.recover();
            check(!oldJobRecord.exists() && victimReceipt.isFile());

            // recover() must not discard staging or modify jobs through a symlinked inbox.
            File symInboxHome = new File(hardHome, "sym-inbox");
            InstallJobs symInboxStore = new InstallJobs(symInboxHome);
            InstallJobs.Job activeJob = new InstallJobs.Job(InstallJobs.newId(), "active.ipa");
            symInboxStore.save(activeJob, "unpacking", "");
            File targetInbox = new File(hardHome, "target-inbox");
            File targetPartFile = new File(new File(targetInbox, activeJob.id + ".part"), "keep.bin");
            write(targetPartFile, "staging");
            check(symInboxStore.inbox.getParentFile().mkdirs());
            Files.createSymbolicLink(symInboxStore.inbox.toPath(), targetInbox.toPath());
            symInboxStore.recover();
            check(targetPartFile.isFile() && symInboxStore.list().get(0).stage.equals("unpacking"));

            System.out.println("InstallJobsTest passed: offline, interruption, isolation, retention and cleanup");
        } finally {
            InstallJobs.deletePart(home);
        }
    }
}
