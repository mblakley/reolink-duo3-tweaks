# Recovering an interrupted recording before the recorder starts

Firmware 4934 continues the 60-second recording split used in 4933. A power cut can leave the open main-stream MP4 without a usable index. On the previous build, the recorder's startup scan could remove that file before the post-start repair could inspect it.

The boot hook waits for the card device, checks that the recorder has yet to mount it, and mounts a supported FAT filesystem for recovery. It looks for interrupted recordings in the most recent recording directories. The repair stages a file outside the recorder's scan, rebuilds its index, restores its original timestamp, and flushes the result before publishing the repaired filename. A receipt lets the next boot resume an interrupted repair. An existing destination keeps its ownership of the filename. The hook supervises the worker and checks that the mounted card has been released before reporting successful recovery.

The repair keeps complete samples from the media stream through the last confirmed picture. When the tail could belong to an incomplete picture, it drops that picture. This can cost one additional picture when the ending is ambiguous. Recovery uses codec parameters from a compatible, indexed reference. Reference checks cover the index and required HEVC parameter headers and identifiers. Playback of the repaired file is part of the field trial.

## December 7 bench verification

- The extracted binary from build 4934 recovered the clean recording in both front-index and appended-index layouts. Both preserved 1,200 video packets, 940 audio packets, and the decoded audio. The recorded-cut fixture preserved exactly 1,182 complete video packets and 909 audio packets and decoded cleanly.
- The media gate covered eight interruption points across the next slice's length and header. A corrupt reference was refused before moving the original or writing a repair receipt.
- The native recovery tests exercised partial writes, failed flushes and timestamp changes, resume after interruption, and supervision of child processes. A disposable FAT image preserved the existing file on a filename collision. A second boot published the repaired recording, kept its timestamp and packet data, and released the test image normally.
- The official builder and final package readback verified the stock boot chain, the package CRC, and the default that home networks disable recording. The finished package contains the reviewed boot hook and an audio-enabled ARM64 recovery binary. See [build 4934 in the artifact log](../builds/BUILD_LOG.md#4934--interrupted-recording-repair-before-the-sd-scan--current-on-the-camera).

## Physical trial

On December 7, the designated test camera booted 4934 and reported home recording disabled. At 23:17:33 Eastern (04:17:33 UTC) the recovery hook mounted the real vfat card and inspected 88 indexed recordings. It released the card normally at 23:17:49 Eastern (04:17:49 UTC), and the recorder's later scan listed existing files.

Two December 8 trials covered power-loss behavior and the missing-index repair:

- The operator cut PoE during an open recording with home cleanup temporarily disabled. The camera's boot scan found a usable index in the interrupted file, and the stock recorder listed it after reboot. Soccer Cam downloaded both the 25.954-second interrupted clip and the 59.959-second completed control. Both decoded fully with video and audio. The main stream's last picture was stamped 09:53:07 Eastern, about 10 to 13 seconds before the observed outage and within the one-minute loss limit.
- A separate test package placed a truncated camera recording with a known missing index on the card immediately after the pre-app mount. The recovery binary, repair logic, and recorder matched the release build. The boot log recorded the missing index, showed 80 video packets and 63 audio packets recovered, and recorded normal card release. The recorder then indexed the published clip. Soccer Cam found one repaired file and downloaded it. Its bytes matched the ARM bench result, both streams decoded fully, and every recovered packet matched the corresponding original packet.

The original 4934 package was restored after both trials. Readback confirmed the mounted card, home recording disabled, and the repaired file still available.

## Repeat the physical trial

1. Confirm the test camera reports build 4934 after the update. Verify it starts normally and retains the expected home recording state.
2. Start an authorized test recording. Pull power during an open main-stream file and record the time from an independent clock visible in the scene. Keep a completed neighboring clip as a control.
3. Restore power. Verify the boot recovery reports the selected reference, worker completion, and normal card release. Confirm the recorder lists the repaired file and continues recording.
4. Download the repaired clip through Soccer Cam and decode the entire video and audio. Compare its last complete frame with the interruption time and the substream. Record the measured tail loss and boot-to-recording time.
5. Confirm completed recordings are intact. Preserve the recovery log and note any missing file, stale frames, or duration mismatch before expanding the trial.
