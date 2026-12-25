// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Application updates.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/TestRegistry.h"

#include "app/UpdateWizardPresentation.h"
#include "core/transfer/InventoryTransferPrivate.h"
#include "platform/system/Console.h"
#include "platform/system/UpdateService.h"
#include "ui/shared/AppUiShared.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

#ifdef _WIN32
constexpr const char* kTestApplicationArchive = "Inventatory-win-x64.zip";

constexpr const char* kTestApplicationChecksums = "SHA256SUMS.txt";

constexpr const char* kTestApplicationInstaller = "Install-Inventatory.ps1";
#endif

#ifndef _WIN32
constexpr const char* kTestApplicationArchive = "Inventatory-linux-x64.tar.gz";

constexpr const char* kTestApplicationChecksums = "SHA256SUMS-linux.txt";

constexpr const char* kTestApplicationInstaller = "Install-Inventatory.sh";
#endif

string currentPlatformReleaseFixture(string fixture) {
#ifndef _WIN32
  const auto replace = [&fixture](const string& before, const string& after) {
    size_t position = 0;
    while ((position = fixture.find(before, position)) != string::npos) {
      fixture.replace(position, before.size(), after);
      position += after.size();
    }
  };
  replace("Inventatory-win-x64.zip", kTestApplicationArchive);
  replace("SHA256SUMS.txt", kTestApplicationChecksums);
  replace("Install-Inventatory.ps1", kTestApplicationInstaller);
#endif
  return fixture;
}

#ifndef _WIN32
void testUpdateDownloadFolderAndInstallDirectory() {
  const auto root = testTempRoot() / ("inventatory-update-helper-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  filesystem::create_directories(root);

  // The download folder is new and private each time, never a predictable name.
  const auto first = createUpdateDownloadDirectory(root);
  const auto second = createUpdateDownloadDirectory(root);
  assert(!first.empty());
  assert(!second.empty());
  assert(first != second);
  assert(first.parent_path() == root);
  assert(first.filename().string().rfind("Inventatory-update-", 0) == 0);
  struct stat status{};
  assert(stat(first.c_str(), &status) == 0);
  assert(S_ISDIR(status.st_mode));
  assert((status.st_mode & 0777) == 0700);
  assert(status.st_uid == geteuid());
  assert(filesystem::is_empty(first, ignored));
  assert(createUpdateDownloadDirectory(root / "missing-parent").empty());

  // An update needs to replace the executable in place: the folder must exist and be writable.
  assert(isInstallDirectoryWritable(root / "inventatory"));
  assert(!isInstallDirectoryWritable(root / "missing-parent" / "inventatory"));
  assert(isInstallDirectoryWritable(filesystem::path()));
  if (geteuid() != 0) {  // root can write to a read-only folder
    const auto readOnly = root / "read-only";
    filesystem::create_directories(readOnly);
    filesystem::permissions(readOnly, filesystem::perms::owner_read | filesystem::perms::owner_exec,
                            filesystem::perm_options::replace);
    assert(!isInstallDirectoryWritable(readOnly / "inventatory"));
    filesystem::permissions(readOnly, filesystem::perms::owner_all, filesystem::perm_options::replace);
  }

  // Abandoned update folders older than a day are swept. Fresh ones, other names, plain files
  // and symbolic links are never touched.
  {
    const auto sweepRoot = root / "sweep";
    filesystem::create_directories(sweepRoot);
    const auto makeFolder = [&](const string& name, chrono::hours age) {
      const auto folder = sweepRoot / name;
      filesystem::create_directories(folder / "nested");
      writeTextFile(folder / "nested" / "Inventatory-linux-x64.tar.gz", "archive");
      filesystem::last_write_time(folder, filesystem::file_time_type::clock::now() - age);
      return folder;
    };
    const auto stale = makeFolder("Inventatory-update-stale1", chrono::hours(48));
    const auto fresh = makeFolder("Inventatory-update-fresh1", chrono::hours(1));
    const auto otherName = makeFolder("Other-update-stale1", chrono::hours(48));
    const auto bareName = makeFolder("Inventatory-update-", chrono::hours(48));
    const auto staleFile = sweepRoot / "Inventatory-update-file";
    writeTextFile(staleFile, "not a folder");
    filesystem::last_write_time(staleFile, filesystem::file_time_type::clock::now() - chrono::hours(48));
    const auto outside = root / "sweep-outside";
    filesystem::create_directories(outside);
    writeTextFile(outside / "keep.txt", "keep");
    const auto linked = sweepRoot / "Inventatory-update-link";
    filesystem::create_directory_symlink(outside, linked);

    assert(removeStaleUpdateDownloadDirectories(sweepRoot) == 1);
    assert(!filesystem::exists(stale));
    assert(filesystem::is_directory(fresh));
    assert(filesystem::is_directory(otherName));
    assert(filesystem::is_directory(bareName));
    assert(filesystem::is_regular_file(staleFile));
    assert(filesystem::is_symlink(linked));
    assert(filesystem::is_regular_file(outside / "keep.txt"));
    // The caller sets the age threshold; a short one sweeps the fresh folder too.
    assert(removeStaleUpdateDownloadDirectories(sweepRoot, chrono::seconds(60)) == 1);
    assert(!filesystem::exists(fresh));
    assert(removeStaleUpdateDownloadDirectories(sweepRoot) == 0);
    assert(removeStaleUpdateDownloadDirectories(root / "missing-parent") == 0);
  }
  filesystem::remove_all(root, ignored);
}
#endif

void testUpdatePreviewPresentation() {
  const auto previewHints = updatePreviewControlHints();
  assert(string(previewHints.title) == "Inventatory Update Available");
  assert(updatePreviewVersionLine("0.1.0", "v0.2.0-rc.2") == "0.1.0 -> v0.2.0-rc.2");
  assert(string(previewHints.releaseNotesHeading) == "Release notes");
  assert(string(previewHints.start) == "Enter");
  assert(string(previewHints.cancel) == "Esc");
  assert(string(previewHints.readNotes) == "Up/Down read notes");
  assert(updatePreviewStartsOnKey(KeyEvent{KeyType::Enter, '\0', ""}));
  assert(!updatePreviewStartsOnKey(KeyEvent{KeyType::Character, 's', ""}));
  assert(!updatePreviewStartsOnKey(KeyEvent{KeyType::Character, 'S', ""}));

  assert(cleanMarkdownInline("[PR #12](https://github.com/pull/12)") == "PR #12");
  assert(cleanMarkdownInline("**Notice:** See [`readme`](https://example.com)") == "Notice: See readme");

  const auto emptyNotes = formatUpdateNotes("", 50);
  assert(emptyNotes.size() == 1);
  assert(emptyNotes[0].kind == UpdateNoteLineKind::Paragraph);
  assert(emptyNotes[0].text == "No release notes were provided for this release.");

  const string sampleMarkdown =
      "### Highlights\n"
      "- Added brand new application icon.\n"
      "- Refined rack labels to make barcode scanning much easier on long shelves.\n"
      "\n"
      "### Fixes\n"
      "- Resolved [`locale bug`](https://github.com/issues/1) on Linux.";

  const auto formatted = formatUpdateNotes(sampleMarkdown, 45);
  assert(!formatted.empty());
  assert(formatted[0].kind == UpdateNoteLineKind::Heading);
  assert(formatted[0].text == "Highlights");
  assert(formatted[1].kind == UpdateNoteLineKind::BulletStart);
  assert(formatted[1].text == "Added brand new application icon.");
  // Long bullet should have wrapped into BulletStart followed by BulletContinuation
  assert(formatted[2].kind == UpdateNoteLineKind::BulletStart);
  assert(formatted[3].kind == UpdateNoteLineKind::BulletContinuation);
  // Followed by empty spacer line
  size_t fixesHeadingIndex = 0;
  for (size_t i = 0; i < formatted.size(); ++i) {
    if (formatted[i].kind == UpdateNoteLineKind::Heading && formatted[i].text == "Fixes") {
      fixesHeadingIndex = i;
      break;
    }
  }
  assert(fixesHeadingIndex > 0);
  assert(formatted[fixesHeadingIndex - 1].kind == UpdateNoteLineKind::Empty);
  assert(formatted[fixesHeadingIndex + 1].kind == UpdateNoteLineKind::BulletStart);
  assert(formatted[fixesHeadingIndex + 1].text == "Resolved locale bug on Linux.");

  // Empty notes width remains within the minimum and available bounds.
  const auto emptyWidth = updateNotesPanelWidth(emptyNotes, 80);
  assert(emptyWidth >= 56);
  assert(emptyWidth <= 80);

  // Formatted notes width is consistent and bounded.
  const auto fullWidth = updateNotesPanelWidth(formatted, 60);
  assert(fullWidth >= 56);
  assert(fullWidth <= 60);

  // Line width helper measures according to kind indents.
  assert(updateNotesLineWidth(formatted[fixesHeadingIndex - 1]) == 0);
  assert(updateNotesLineWidth(formatted[0]) == 2 + static_cast<int>(displayWidth("Highlights")) + 2);
  assert(updateNotesLineWidth(formatted[1]) == 4 + static_cast<int>(displayWidth("Added brand new application icon.")) + 2);

  // Panel width is stable across repeated calls.
  const auto scroll0 = updateNotesPanelWidth(formatted, 60);
  const auto scroll5 = updateNotesPanelWidth(formatted, 60);
  assert(scroll0 == scroll5);
}

void testVersionComparison() {
  assert(isVersionNewer("v0.1.1", "0.1.0"));
  assert(isVersionNewer("0.1.1", "0.1.0"));
  assert(isVersionNewer("v1.2.3.1", "1.2.3"));
  assert(!isVersionNewer("0.1.0", "0.1.0"));
  assert(!isVersionNewer("preview", "0.1.0"));
  assert(isUpdateCheckDue(true, 0, 100));
  assert(!isUpdateCheckDue(false, 0, 100));
  assert(!isUpdateCheckDue(true, 100, 100 + 60));
  assert(isUpdateCheckDue(true, 100, 100 + 24 * 60 * 60));
  // A stored time in the future (a clock that was once ahead) must not postpone checks.
  assert(isUpdateCheckDue(true, 100 + 30 * 24 * 60 * 60, 100));
  assert(!isUpdateCheckDue(false, 100 + 30 * 24 * 60 * 60, 100));
  assert(updateEtaSeconds(50, 100, 10.0) == 5.0);
  assert(updateEtaSeconds(100, 100, 10.0) == 0.0);
  assert(updateEtaSeconds(0, 0, 10.0) == 0.0);
}

void testReleaseMetadataParsing() {
  const string releaseJson = currentPlatformReleaseFixture(
      R"({
          "tag_name": "v1.2.3",
          "html_url": "https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3",
          "body": "Fixes\n\u2605 safer updates",
          "assets": [
            {"name": "Inventatory-win-x64.zip"},
            {"name": "SHA256SUMS.txt"},
            {"name": "Install-Inventatory.ps1"}
          ]
        })");
  const auto metadata = parseReleaseMetadata(releaseJson, "1.2.0", "Kwiatens/Inventatory-Software");
  assert(metadata.completed);
  assert(metadata.updateAvailable);
  assert(metadata.latestVersion == "v1.2.3");
  assert(metadata.releaseNotes == "Fixes\n\xE2\x98\x85 safer updates");

  const auto prereleaseMetadata = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"([{"tag_name":"v1.2.4-rc.1","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.4-rc.1","body":"candidate","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]}])"),
      "1.2.3", "Kwiatens/Inventatory-Software");
  assert(prereleaseMetadata.completed);
  assert(prereleaseMetadata.updateAvailable);
  assert(prereleaseMetadata.latestVersion == "v1.2.4-rc.1");
  const auto nestedUrlMetadata = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"v1.2.5","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.5","body":"notes","author":{"html_url":"https://github.com/example"},"assets":[{"name":"Inventatory-win-x64.zip","uploader":{"html_url":"https://github.com/example"}},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(nestedUrlMetadata.completed);
  assert(nestedUrlMetadata.updateAvailable);
  assert(nestedUrlMetadata.latestVersion == "v1.2.5");
  const auto emptyOptionalChannel = parseReleaseMetadata(
      "[]", "0.1.0", "Kwiatens/Inventatory-Firmware", false);
  assert(emptyOptionalChannel.completed);
  assert(!emptyOptionalChannel.updateAvailable);
  assert(emptyOptionalChannel.latestVersion.empty());
  assert(isVersionNewer("v1.2.0-rc.2", "v1.2.0-rc.1"));
  assert(isVersionNewer("v1.2.0", "v1.2.0-rc.1"));
  assert(!isVersionNewer("v1.2.0-rc.1", "v1.2.0"));

  const auto missingAsset = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"v1.2.3","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3","body":"notes","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!missingAsset.completed);
  const auto invalidTag = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"release","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/release","body":"notes","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!invalidTag.completed);
  const auto invalidUrl = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"v1.2.3","html_url":"https://example.com/release","body":"notes","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!invalidUrl.completed);
  string oversizedNotes(64U * 1024U + 1U, 'x');
  const auto oversized = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          "{\"tag_name\":\"v1.2.3\",\"html_url\":\"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3\",\"body\":\"" +
          oversizedNotes +
          "\",\"assets\":[{\"name\":\"Inventatory-win-x64.zip\"},{\"name\":\"SHA256SUMS.txt\"},{\"name\":\"Install-Inventatory.ps1\"}]}") ,
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!oversized.completed);
  const auto malformedNotes = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          "{\"tag_name\":\"v1.2.3\",\"html_url\":\"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3\",\"body\":\"bad\nnotes\",\"assets\":[{\"name\":\"Inventatory-win-x64.zip\"},{\"name\":\"SHA256SUMS.txt\"},{\"name\":\"Install-Inventatory.ps1\"}]}") ,
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!malformedNotes.completed);

  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2.3", kTestApplicationArchive) ==
         string("https://github.com/Kwiatens/Inventatory-Software/releases/download/v1.2.3/") + kTestApplicationArchive);
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2.3-rc.1", kTestApplicationArchive) ==
         string("https://github.com/Kwiatens/Inventatory-Software/releases/download/v1.2.3-rc.1/") + kTestApplicationArchive);
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v0.2.0-rc.2", kTestApplicationArchive) ==
         string("https://github.com/Kwiatens/Inventatory-Software/releases/download/v0.2.0-rc.2/") + kTestApplicationArchive);
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Firmware", "v0.2.9", "firmware.ota") ==
         "https://github.com/Kwiatens/Inventatory-Firmware/releases/download/v0.2.9/firmware.ota");
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2.3", "Other-File.zip").empty());
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2", kTestApplicationArchive).empty());
  assert(buildReleaseAssetUrl("evil/repo/extra", "v1.2.3", kTestApplicationArchive).empty());

  string downloadError;
  assert(!downloadReleaseAsset(string("https://example.invalid/") + kTestApplicationArchive,
                               testTempRoot() / "inventatory-update-url-test.zip", {}, downloadError));
  assert(downloadError == "The update asset URL is not an approved GitHub download");

  const string archiveHash(64U, 'a');
  const string installerHash(64U, 'b');
  string expectedChecksum = string(archiveHash + "  ") + kTestApplicationArchive + "\n" + installerHash + " *" +
                            kTestApplicationInstaller + "\n";
  string parsedHash;
  assert(parseSha256Checksum(expectedChecksum, kTestApplicationArchive, parsedHash));
  assert(parsedHash == archiveHash);
  assert(parseSha256Checksum(expectedChecksum, kTestApplicationInstaller, parsedHash));
  assert(parsedHash == installerHash);
  assert(!parseSha256Checksum(expectedChecksum, kTestApplicationChecksums, parsedHash));
  assert(!parseSha256Checksum(string(archiveHash + "  ") + kTestApplicationArchive + "\n" + archiveHash + "  " +
                              kTestApplicationArchive + "\n", kTestApplicationArchive, parsedHash));

  const auto hashPath = testTempRoot() / "inventatory-update-hash-test.txt";
  ofstream hashFile(hashPath, ios::binary | ios::trunc);
  hashFile << "abc";
  hashFile.close();
  string hashError;
  assert(verifyReleaseFileSha256(hashPath,
                                 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", hashError));
  assert(!verifyReleaseFileSha256(hashPath, string(64U, '0'), hashError));
  error_code removeError;
  filesystem::remove(hashPath, removeError);
  assert(!removeError);
}

// The installer runs with the rights of the user, so nothing but the files of a release is fetched.
void testOnlyTheFilesOfAReleaseAreDownloaded() {
  const string installer = kUpdateInstallerAsset;
  const string release = "https://github.com/Kwiatens/Inventatory-Software/releases/download/v1.2.3/";
  const auto errorFor = [](const string& url) {
    string error;
    assert(!downloadReleaseAsset(url, testTempRoot() / "never-downloaded", {}, error));
    return error;
  };
  const string refused = "The update asset URL is not an approved GitHub download";
  assert(errorFor(release + "another-file.sh") == refused);
  assert(errorFor(release + "folder/" + installer) == refused);
  assert(errorFor("http://github.com/Kwiatens/Inventatory-Software/releases/download/v1.2.3/" + installer) == refused);
  assert(errorFor("https://github.example/x/y/releases/download/v1.2.3/" + installer) == refused);
  assert(errorFor("https://github.com/releases/download/v1.2.3/" + installer) == refused);
#ifndef _WIN32
  // The right address is tried. It stops at this proxy and never reaches the network.
  const ScopedEnvironment proxy("https_proxy", "http://127.0.0.1:1");
  assert(errorFor(release + installer) != refused);
#endif
}

void testAnUpdateWithAChangedFileIsRefused() {
  const auto folder = testTempRoot() / "changed-update";
  filesystem::create_directories(folder);
  const auto archive = folder / kUpdateArchiveAsset;
  const auto installer = folder / kUpdateInstallerAsset;
  const auto checksums = folder / kUpdateChecksumsAsset;
  const auto write = [](const filesystem::path& path, const string& text) { ofstream(path, ios::binary) << text; };
  write(archive, "archive");
  write(installer, "installer");
  string archiveHash, installerHash, error;
  assert(inventory_transfer_detail::sha256File(archive, archiveHash, error));
  assert(inventory_transfer_detail::sha256File(installer, installerHash, error));
  write(checksums, archiveHash + "  " + kUpdateArchiveAsset + "\n" + installerHash + "  " + kUpdateInstallerAsset + "\n");
  assert(verifyReleaseFiles(checksums, archive, installer, error));

  write(archive, "Archive");
  assert(!verifyReleaseFiles(checksums, archive, installer, error));
  write(archive, "archive");
  write(installer, "Installer");
  assert(!verifyReleaseFiles(checksums, archive, installer, error));
  write(installer, "installer");
  write(checksums, archiveHash + "  " + kUpdateArchiveAsset + "\n");  // the installer is not listed
  assert(!verifyReleaseFiles(checksums, archive, installer, error));
  filesystem::remove(checksums);
  assert(!verifyReleaseFiles(checksums, archive, installer, error));
}

}  // namespace

void inventatory_test::registerUpdateTests(TestList& tests) {
#ifndef _WIN32
  tests.add("update", "UpdateDownloadFolderAndInstallDirectory", testUpdateDownloadFolderAndInstallDirectory);
#endif
  tests.add("update", "UpdatePreviewPresentation", testUpdatePreviewPresentation);
  tests.add("update", "VersionComparison", testVersionComparison);
  tests.add("update", "ReleaseMetadataParsing", testReleaseMetadataParsing);
  tests.add("update", "OnlyTheFilesOfAReleaseAreDownloaded", testOnlyTheFilesOfAReleaseAreDownloaded);
  tests.add("update", "AnUpdateWithAChangedFileIsRefused", testAnUpdateWithAChangedFileIsRefused);
}
