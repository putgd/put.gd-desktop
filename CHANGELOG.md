# Changelog

All notable changes to put.gd, newest first. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/). put.gd uses calendar
versions `YY.MDD.N`: the UTC date of the released commit (month times 100 plus
day) and its commit count.

`tools/releases/promote.py --open` writes the `[Unreleased]` section from the
pull requests merged since the previous stable release, curated in its
`changelog: next stable release` pull request. Once the stable release is
published, `promote.py --finalize vYY.MDD.N` names the section after it; the
date is the day it was published.

## [27.101.13331] - 2027-01-01

### Before you update

- **Finish your recordings first.** Save, upload or discard every recording that is open for review. Version 26.1221.9027 deletes unsaved recordings when it quits. ([#3518](https://github.com/putgd/put.gd-desktop/issues/3518)) ([#4553](https://github.com/putgd/put.gd-desktop/issues/4553))
- **If a recording of a scaled display can't be saved,** try another format before you close the review. The new version fixes this problem. On GNOME, WebM, GIF and MP4 with H.265 work. For a whole screen on KDE Plasma, GIF and WebP work at 125% on a 1920×1080 display, but no format works at 150% or more. In that case, leave the review open and copy `working.mkv` from the newest folder in `~/.local/share/putgd/recording/`. It's the original, without your covers and cuts. ([#3518](https://github.com/putgd/put.gd-desktop/issues/3518)) ([#4553](https://github.com/putgd/put.gd-desktop/issues/4553))
- **Restart put.gd after the update.** After a package update the old version keeps running, and its screenshots and recordings can fail. Select **Restart put.gd** in the notice. If you don't see one, quit put.gd and open it again. ([#4572](https://github.com/putgd/put.gd-desktop/pull/4572)) ([#4267](https://github.com/putgd/put.gd-desktop/pull/4267))
- **On GNOME Wayland, log out and back in once** to load the new put.gd extension. Pins, the color picker and the pixel ruler need it. ([#4124](https://github.com/putgd/put.gd-desktop/pull/4124)) ([#4125](https://github.com/putgd/put.gd-desktop/pull/4125))

### Added

- Pin a picture above your other windows. Choose **Pin to screen** and select an area, or pin an image from History or the image editor. Drag to move it, scroll to zoom and hold Ctrl while you scroll to change its opacity. ([#4124](https://github.com/putgd/put.gd-desktop/pull/4124))
- Pick a color from the screen as hex, RGB or HSL, or measure a distance with the pixel ruler. ([#4125](https://github.com/putgd/put.gd-desktop/pull/4125))
- In the image editor, paste or insert a picture as a layer you can move and resize. Blur, Pixelate, Highlight, Redact and text recognition work on it too. Pasted or inserted pictures aren't checked for private text before an upload, so check them with **Quick redact**. ([#4227](https://github.com/putgd/put.gd-desktop/pull/4227)) ([#4245](https://github.com/putgd/put.gd-desktop/pull/4245))
- Point a speech bubble at a detail, or enlarge the detail with a round or rectangular magnifier. ([#4259](https://github.com/putgd/put.gd-desktop/pull/4259)) ([#4263](https://github.com/putgd/put.gd-desktop/pull/4263))
- Delete a capture that is only on this computer from **History**. put.gd names the files and asks first, then moves the saved picture and its original to the trash. ([#4605](https://github.com/putgd/put.gd-desktop/pull/4605))
- On Hyprland, **Capture window** in the tray menu lets you click the window you want. ([#4345](https://github.com/putgd/put.gd-desktop/pull/4345))
- On Wayland, drag the recording controls out of the way by their background. ([#3409](https://github.com/putgd/put.gd-desktop/pull/3409))
- put.gd asks the desktop to keep the screen on while you record. ([#4614](https://github.com/putgd/put.gd-desktop/pull/4614))
- Quick redact also covers bank account numbers (IBAN), license keys, meeting passcodes, contact and payment QR codes, and Wi-Fi passwords with German, French or Spanish labels. ([#3838](https://github.com/putgd/put.gd-desktop/pull/3838)) ([#3890](https://github.com/putgd/put.gd-desktop/pull/3890)) ([#3870](https://github.com/putgd/put.gd-desktop/pull/3870)) ([#3833](https://github.com/putgd/put.gd-desktop/pull/3833)) ([#3824](https://github.com/putgd/put.gd-desktop/pull/3824))
- Set file names for recordings, limits for GIF and WebP, and how long logs are kept in Settings. ([#4241](https://github.com/putgd/put.gd-desktop/pull/4241))
- Install put.gd on Hannah Montana Linux, where it has its own theme. ([#4043](https://github.com/putgd/put.gd-desktop/pull/4043)) ([#4048](https://github.com/putgd/put.gd-desktop/pull/4048))

### Changed

- put.gd keeps a recording you haven't saved, uploaded or discarded when it quits or crashes, or when you log out. A notification says where the file is. Find it later in **History → Manage → Open recovered recordings**. It's the original, without your covers, blurs or other edits. These files use disk space until you delete them. In our tests, 45 minutes at 1920×1080 took 0.4 to 2.1 GB. ([#4603](https://github.com/putgd/put.gd-desktop/pull/4603))
- On KDE Plasma, logging out closes an open recording review without a question and keeps the recording. ([#4634](https://github.com/putgd/put.gd-desktop/pull/4634)) ([#4641](https://github.com/putgd/put.gd-desktop/pull/4641))
- Removing a destination also deletes its saved login from the system keychain. For Proton Drive, put.gd signs out at Proton too. A login that another destination uses stays. ([#3142](https://github.com/putgd/put.gd-desktop/pull/3142)) ([#3273](https://github.com/putgd/put.gd-desktop/pull/3273)) ([#4655](https://github.com/putgd/put.gd-desktop/pull/4655))
- A scrolling capture you finish yourself ends where you stopped, even if you had scrolled further down before. ([#4081](https://github.com/putgd/put.gd-desktop/pull/4081))
- Recordings on scaled displays use the screen's real pixels. Regions and whole screens on GNOME, and regions on KDE Plasma, have more pixels than before. ([#4563](https://github.com/putgd/put.gd-desktop/pull/4563)) ([#3501](https://github.com/putgd/put.gd-desktop/pull/3501))
- 100% in the image editor now means one image pixel per screen pixel. On a scaled display, pictures look smaller and sharper than before. Saved files don't change. ([#4538](https://github.com/putgd/put.gd-desktop/pull/4538))
- Animated WebP recordings save faster, but the files are larger. In our tests they grew by 7% to 17%. ([#4643](https://github.com/putgd/put.gd-desktop/pull/4643))
- Screenshots, edited images and long scrolling captures save faster. Edited photos are about 15% larger. ([#4260](https://github.com/putgd/put.gd-desktop/pull/4260)) ([#4347](https://github.com/putgd/put.gd-desktop/pull/4347)) ([#4418](https://github.com/putgd/put.gd-desktop/pull/4418)) ([#4496](https://github.com/putgd/put.gd-desktop/pull/4496))
- Recordings save faster as MP4 or WebM if you haven't resized, covered or drawn on them. ([#4281](https://github.com/putgd/put.gd-desktop/pull/4281)) ([#4642](https://github.com/putgd/put.gd-desktop/pull/4642))
- On newer AMD graphics cards, the working file of a recording takes much less space. Recording on Wayland also uses less of the processor. ([#4288](https://github.com/putgd/put.gd-desktop/pull/4288)) ([#3594](https://github.com/putgd/put.gd-desktop/pull/3594)) ([#3687](https://github.com/putgd/put.gd-desktop/pull/3687))
- put.gd starts faster with a large History, and Settings opens faster. In the background, put.gd no longer wakes up every second. ([#4289](https://github.com/putgd/put.gd-desktop/pull/4289)) ([#4353](https://github.com/putgd/put.gd-desktop/pull/4353)) ([#4292](https://github.com/putgd/put.gd-desktop/pull/4292)) ([#4250](https://github.com/putgd/put.gd-desktop/pull/4250))
- Region captures on GNOME Wayland are ready sooner. So are captures with **Screenshot first** on Linux Mint. ([#3808](https://github.com/putgd/put.gd-desktop/pull/3808)) ([#3827](https://github.com/putgd/put.gd-desktop/pull/3827)) ([#4670](https://github.com/putgd/put.gd-desktop/pull/4670))
- Uploading several files at once is faster with SFTP, WebDAV, Nextcloud and Google Drive when the connection has a delay. ([#4352](https://github.com/putgd/put.gd-desktop/pull/4352)) ([#4355](https://github.com/putgd/put.gd-desktop/pull/4355)) ([#4358](https://github.com/putgd/put.gd-desktop/pull/4358)) ([#4659](https://github.com/putgd/put.gd-desktop/pull/4659))
- Deleting SFTP uploads from History is faster, and so is deleting several S3 uploads at once. ([#4668](https://github.com/putgd/put.gd-desktop/pull/4668)) ([#4683](https://github.com/putgd/put.gd-desktop/pull/4683))
- Select a notification about a capture or upload to see that item in History. Notifications that offer a link still open the link, except on X11 outside Linux Mint. ([#4533](https://github.com/putgd/put.gd-desktop/pull/4533)) ([#4461](https://github.com/putgd/put.gd-desktop/pull/4461))
- **Soft shadow** has the same strength with every padding and with square corners, so some styled screenshots look darker around the edge. ([#3034](https://github.com/putgd/put.gd-desktop/pull/3034))

### Fixed

**Recording**

- A recording of a scaled display can be saved. This is the problem described under **Before you update**. On GNOME, MP4 failed for regions and whole screens. On KDE Plasma, whole screens failed. ([#4563](https://github.com/putgd/put.gd-desktop/pull/4563)) ([#3533](https://github.com/putgd/put.gd-desktop/pull/3533))
- Window recordings on a scaled GNOME display no longer lose their right and bottom parts. On KDE Plasma they have the right size. ([#4570](https://github.com/putgd/put.gd-desktop/pull/4570)) ([#3625](https://github.com/putgd/put.gd-desktop/pull/3625))
- If a recording fails midway or the desktop stops sharing the screen, put.gd keeps what it has so far and says why it ended. ([#4591](https://github.com/putgd/put.gd-desktop/pull/4591)) ([#4104](https://github.com/putgd/put.gd-desktop/pull/4104)) ([#4612](https://github.com/putgd/put.gd-desktop/pull/4612))
- On AMD graphics cards, very small recordings can be saved as MP4. ([#4577](https://github.com/putgd/put.gd-desktop/pull/4577))
- Recordings on Hyprland and Budgie no longer start with a still picture. On a busy KDE Plasma desktop the picture no longer freezes while the sound goes on. ([#3107](https://github.com/putgd/put.gd-desktop/pull/3107)) ([#3852](https://github.com/putgd/put.gd-desktop/pull/3852))
- 4K recordings drop fewer frames. ([#3912](https://github.com/putgd/put.gd-desktop/pull/3912)) ([#4055](https://github.com/putgd/put.gd-desktop/pull/4055))
- Saved MP4 and WebM files show the right colors in Firefox and Chrome. ([#4291](https://github.com/putgd/put.gd-desktop/pull/4291))
- Long recordings no longer stop saving after 10 minutes. ([#3987](https://github.com/putgd/put.gd-desktop/pull/3987))
- If saving over an existing file fails, the old file stays. ([#4203](https://github.com/putgd/put.gd-desktop/pull/4203))
- Screenshots taken during a recording no longer show put.gd's frame and controls. ([#4546](https://github.com/putgd/put.gd-desktop/pull/4546)) ([#4580](https://github.com/putgd/put.gd-desktop/pull/4580))
- Recording a window on Hyprland no longer shrinks it. ([#2901](https://github.com/putgd/put.gd-desktop/pull/2901))
- The recording review fits small screens and shows the whole video. ([#3319](https://github.com/putgd/put.gd-desktop/pull/3319)) ([#3500](https://github.com/putgd/put.gd-desktop/pull/3500)) ([#3459](https://github.com/putgd/put.gd-desktop/pull/3459))

**Scrolling capture**

- put.gd warns you more often when parts of a scrolling capture may be missing, repeated or in the wrong order. ([#3012](https://github.com/putgd/put.gd-desktop/pull/3012)) ([#3334](https://github.com/putgd/put.gd-desktop/pull/3334)) ([#3611](https://github.com/putgd/put.gd-desktop/pull/3611)) ([#4040](https://github.com/putgd/put.gd-desktop/pull/4040)) ([#4057](https://github.com/putgd/put.gd-desktop/pull/4057)) ([#4084](https://github.com/putgd/put.gd-desktop/pull/4084)) ([#4625](https://github.com/putgd/put.gd-desktop/pull/4625))
- Auto-scroll leaves out fewer rows of tables and file lists, and it no longer stops or pauses by itself as often. ([#3060](https://github.com/putgd/put.gd-desktop/pull/3060)) ([#3074](https://github.com/putgd/put.gd-desktop/pull/3074)) ([#3092](https://github.com/putgd/put.gd-desktop/pull/3092)) ([#4476](https://github.com/putgd/put.gd-desktop/pull/4476)) ([#4610](https://github.com/putgd/put.gd-desktop/pull/4610)) ([#3314](https://github.com/putgd/put.gd-desktop/pull/3314)) ([#3558](https://github.com/putgd/put.gd-desktop/pull/3558))
- Scrolling captures keep more of the page beside videos, live chats, adverts, side menus and fixed headers. ([#3226](https://github.com/putgd/put.gd-desktop/pull/3226)) ([#4086](https://github.com/putgd/put.gd-desktop/pull/4086)) ([#3726](https://github.com/putgd/put.gd-desktop/pull/3726)) ([#4375](https://github.com/putgd/put.gd-desktop/pull/4375)) ([#4037](https://github.com/putgd/put.gd-desktop/pull/4037)) ([#4038](https://github.com/putgd/put.gd-desktop/pull/4038)) ([#3989](https://github.com/putgd/put.gd-desktop/pull/3989))
- Pages that change their background color, or load pictures as you scroll, no longer get blocks of the wrong color as often. ([#3793](https://github.com/putgd/put.gd-desktop/pull/3793)) ([#3939](https://github.com/putgd/put.gd-desktop/pull/3939)) ([#4083](https://github.com/putgd/put.gd-desktop/pull/4083)) ([#4148](https://github.com/putgd/put.gd-desktop/pull/4148))
- Scrolling captures get past a video that fills the first screen in more cases, by hand and with Auto-scroll. ([#4085](https://github.com/putgd/put.gd-desktop/pull/4085)) ([#4103](https://github.com/putgd/put.gd-desktop/pull/4103)) ([#4131](https://github.com/putgd/put.gd-desktop/pull/4131))
- At 125%, 150% and 175%, scrolling captures follow Kate, Konsole, Dolphin and Okular better. ([#3248](https://github.com/putgd/put.gd-desktop/pull/3248)) ([#4044](https://github.com/putgd/put.gd-desktop/pull/4044)) ([#4653](https://github.com/putgd/put.gd-desktop/pull/4653)) ([#4458](https://github.com/putgd/put.gd-desktop/pull/4458)) ([#4107](https://github.com/putgd/put.gd-desktop/pull/4107))
- In Konsole, lines keep their first character, also at 200%. ([#3743](https://github.com/putgd/put.gd-desktop/pull/3743)) ([#4653](https://github.com/putgd/put.gd-desktop/pull/4653)) ([#4669](https://github.com/putgd/put.gd-desktop/pull/4669))
- On Omarchy, selecting **Done** no longer cuts off the last corner of the page under put.gd's bar. Other desktops with the bar inside the area keep their last rows too. ([#4671](https://github.com/putgd/put.gd-desktop/pull/4671)) ([#4431](https://github.com/putgd/put.gd-desktop/pull/4431))
- On Omarchy at 150%, scrolling captures of a see-through terminal no longer get a grey block beside the text. ([#4684](https://github.com/putgd/put.gd-desktop/pull/4684))
- Auto-scroll is less likely to scroll a box inside the page instead of the page, or to add the box's hidden rows. ([#4532](https://github.com/putgd/put.gd-desktop/pull/4532)) ([#4566](https://github.com/putgd/put.gd-desktop/pull/4566)) ([#4595](https://github.com/putgd/put.gd-desktop/pull/4595))

**Screenshots**

- put.gd's own window, menus and notifications no longer end up in your screenshots on Linux Mint, KDE Plasma, Hyprland and GNOME as often. ([#3083](https://github.com/putgd/put.gd-desktop/pull/3083)) ([#3088](https://github.com/putgd/put.gd-desktop/pull/3088)) ([#3141](https://github.com/putgd/put.gd-desktop/pull/3141)) ([#3847](https://github.com/putgd/put.gd-desktop/pull/3847)) ([#3875](https://github.com/putgd/put.gd-desktop/pull/3875)) ([#4122](https://github.com/putgd/put.gd-desktop/pull/4122))
- Window captures on GNOME include open menus and tooltips. ([#3859](https://github.com/putgd/put.gd-desktop/pull/3859))
- Hotkeys work while GNOME's Activities overview is open. ([#3885](https://github.com/putgd/put.gd-desktop/pull/3885))
- On Linux Mint, the region selection stays when another window opens. ([#4559](https://github.com/putgd/put.gd-desktop/pull/4559))
- With two monitors, the region selector and the countdown start on the monitor with the pointer. **Screenshot first** takes all monitors at the same moment. ([#2900](https://github.com/putgd/put.gd-desktop/pull/2900)) ([#2936](https://github.com/putgd/put.gd-desktop/pull/2936)) ([#3537](https://github.com/putgd/put.gd-desktop/pull/3537))
- **Capture monitor** works on Budgie with one monitor while an app hides the pointer, and **Capture window** works on Hyprland while a window changes its size. ([#3614](https://github.com/putgd/put.gd-desktop/pull/3614)) ([#3553](https://github.com/putgd/put.gd-desktop/pull/3553))
- On X11, a region can start on GNOME's top bar or dock. If an open menu blocks the selection, put.gd tells you. ([#4468](https://github.com/putgd/put.gd-desktop/pull/4468)) ([#4446](https://github.com/putgd/put.gd-desktop/pull/4446))
- Hotkeys stay set when you swap them on KDE Plasma, change one on Budgie or switch themes on Omarchy. ([#3325](https://github.com/putgd/put.gd-desktop/pull/3325)) ([#3397](https://github.com/putgd/put.gd-desktop/pull/3397)) ([#3703](https://github.com/putgd/put.gd-desktop/pull/3703))

**Quick redact, text and the image editor**

- Quick redact and the check before an upload find more private text in large screenshots, small type and misread words. This covers email and IP addresses, card numbers, keys, tokens and recovery codes. ([#2873](https://github.com/putgd/put.gd-desktop/pull/2873)) ([#2910](https://github.com/putgd/put.gd-desktop/pull/2910)) ([#3111](https://github.com/putgd/put.gd-desktop/pull/3111)) ([#3672](https://github.com/putgd/put.gd-desktop/pull/3672)) ([#3792](https://github.com/putgd/put.gd-desktop/pull/3792)) ([#3830](https://github.com/putgd/put.gd-desktop/pull/3830)) ([#4041](https://github.com/putgd/put.gd-desktop/pull/4041)) ([#4045](https://github.com/putgd/put.gd-desktop/pull/4045)) ([#4077](https://github.com/putgd/put.gd-desktop/pull/4077)) ([#4079](https://github.com/putgd/put.gd-desktop/pull/4079)) ([#3000](https://github.com/putgd/put.gd-desktop/pull/3000))
- Quick redact leaves more ordinary text readable, such as order numbers, times and mentions. ([#4073](https://github.com/putgd/put.gd-desktop/pull/4073)) ([#2981](https://github.com/putgd/put.gd-desktop/pull/2981)) ([#4071](https://github.com/putgd/put.gd-desktop/pull/4071)) ([#4065](https://github.com/putgd/put.gd-desktop/pull/4065))
- **Copy text** keeps columns and tables in order on large pages, and no longer times out on dense pages. ([#3007](https://github.com/putgd/put.gd-desktop/pull/3007)) ([#3038](https://github.com/putgd/put.gd-desktop/pull/3038)) ([#3307](https://github.com/putgd/put.gd-desktop/pull/3307)) ([#3715](https://github.com/putgd/put.gd-desktop/pull/3715)) ([#4067](https://github.com/putgd/put.gd-desktop/pull/4067)) ([#3264](https://github.com/putgd/put.gd-desktop/pull/3264))
- **Copy text** keeps currency signs and puts fewer stray accents into code and paths. ([#3799](https://github.com/putgd/put.gd-desktop/pull/3799)) ([#3803](https://github.com/putgd/put.gd-desktop/pull/3803)) ([#4076](https://github.com/putgd/put.gd-desktop/pull/4076))
- Emoji show in color in text labels and album captions. ([#3766](https://github.com/putgd/put.gd-desktop/pull/3766)) ([#3887](https://github.com/putgd/put.gd-desktop/pull/3887)) ([#3899](https://github.com/putgd/put.gd-desktop/pull/3899))
- The editor opens large 16-bit PNG files, and shows blur and transparency correctly. ([#3806](https://github.com/putgd/put.gd-desktop/pull/3806)) ([#3775](https://github.com/putgd/put.gd-desktop/pull/3775)) ([#3797](https://github.com/putgd/put.gd-desktop/pull/3797))
- If you copied something before you selected **Upload** in the editor or the recording review, the new link still reaches your clipboard. ([#4472](https://github.com/putgd/put.gd-desktop/pull/4472)) ([#4600](https://github.com/putgd/put.gd-desktop/pull/4600))

**Uploads and destinations**

- Large Proton Drive uploads no longer stop after two minutes while data is still moving. ([#3986](https://github.com/putgd/put.gd-desktop/pull/3986))
- Two uploads with the same name no longer replace each other on servers that ignore put.gd's check, such as Garage and some WebDAV servers. ([#4428](https://github.com/putgd/put.gd-desktop/pull/4428))
- put.gd says when a locked keychain or KDE wallet is the problem, and asks for its password less often. ([#3070](https://github.com/putgd/put.gd-desktop/pull/3070)) ([#3089](https://github.com/putgd/put.gd-desktop/pull/3089)) ([#3124](https://github.com/putgd/put.gd-desktop/pull/3124)) ([#3330](https://github.com/putgd/put.gd-desktop/pull/3330))
- On Fedora 45, put.gd can unlock the keyring after an automatic login. ([#3975](https://github.com/putgd/put.gd-desktop/pull/3975)) ([#4052](https://github.com/putgd/put.gd-desktop/pull/4052)) ([#4053](https://github.com/putgd/put.gd-desktop/pull/4053))
- **Test upload** uses the login you just typed. A half-finished destination no longer stops Settings from saving. ([#3811](https://github.com/putgd/put.gd-desktop/pull/3811)) ([#3108](https://github.com/putgd/put.gd-desktop/pull/3108)) ([#4489](https://github.com/putgd/put.gd-desktop/pull/4489))
- **Save to keychain** keeps what you typed until the login is stored. ([#4338](https://github.com/putgd/put.gd-desktop/pull/4338)) ([#4367](https://github.com/putgd/put.gd-desktop/pull/4367)) ([#4371](https://github.com/putgd/put.gd-desktop/pull/4371))
- Selecting **Test upload and link** while its tooltip shows no longer crashes the window. ([#4334](https://github.com/putgd/put.gd-desktop/pull/4334))
- Uploads and albums you start right after put.gd opens wait for your saved logins instead of failing. ([#4442](https://github.com/putgd/put.gd-desktop/pull/4442)) ([#4450](https://github.com/putgd/put.gd-desktop/pull/4450))
- An unfinished destination no longer blocks captures and uploads that don't use it, though screen captures still stop if you typed a login or encryption passphrase and haven't saved it. If something does block an action, put.gd names it and has a button that opens the right page. ([#4681](https://github.com/putgd/put.gd-desktop/pull/4681))

**Files, History and windows**

- On Ubuntu 24.04 and Linux Mint 22, a full disk no longer leaves a cut-off file that put.gd reports as saved. ([#2818](https://github.com/putgd/put.gd-desktop/pull/2818))
- Uploads that stopped because put.gd quit show in History with **Retry upload**. ([#4123](https://github.com/putgd/put.gd-desktop/pull/4123))
- History stays usable while the disk is busy. ([#3685](https://github.com/putgd/put.gd-desktop/pull/3685))
- put.gd's windows fit small screens and half-screen tiles. ([#3046](https://github.com/putgd/put.gd-desktop/pull/3046)) ([#3819](https://github.com/putgd/put.gd-desktop/pull/3819)) ([#4111](https://github.com/putgd/put.gd-desktop/pull/4111)) ([#4581](https://github.com/putgd/put.gd-desktop/pull/4581))
- On GNOME, put.gd follows dark mode. ([#3821](https://github.com/putgd/put.gd-desktop/pull/3821))
- Links you open from put.gd bring the browser to the front on most Wayland desktops. See **Known issues** for Debian 13 and Budgie. ([#3126](https://github.com/putgd/put.gd-desktop/pull/3126)) ([#3146](https://github.com/putgd/put.gd-desktop/pull/3146))
- The tray icon is readable on light panels on Omarchy, Budgie and Hyprland with Waybar. On KDE Plasma and GNOME with X11, the icons in the tray menu are readable on light menus. ([#2938](https://github.com/putgd/put.gd-desktop/pull/2938)) ([#3450](https://github.com/putgd/put.gd-desktop/pull/3450)) ([#3900](https://github.com/putgd/put.gd-desktop/pull/3900)) ([#4453](https://github.com/putgd/put.gd-desktop/pull/4453))
- put.gd tells you when your desktop has no tray icon. ([#3925](https://github.com/putgd/put.gd-desktop/pull/3925))
- Warnings go away by themselves on Linux Mint, and notifications keep their buttons in KDE Plasma's list. ([#3388](https://github.com/putgd/put.gd-desktop/pull/3388)) ([#3963](https://github.com/putgd/put.gd-desktop/pull/3963)) ([#4518](https://github.com/putgd/put.gd-desktop/pull/4518))
- Screen readers announce errors, status lines and more controls by name. ([#2933](https://github.com/putgd/put.gd-desktop/pull/2933)) ([#2971](https://github.com/putgd/put.gd-desktop/pull/2971)) ([#3277](https://github.com/putgd/put.gd-desktop/pull/3277)) ([#3365](https://github.com/putgd/put.gd-desktop/pull/3365)) ([#3932](https://github.com/putgd/put.gd-desktop/pull/3932))

**Updates and the AppImage**

- The AppImage starts on a fresh Ubuntu 26.04. ([#3154](https://github.com/putgd/put.gd-desktop/pull/3154))
- From this version on, opening a newer AppImage replaces the one that is running. ([#3708](https://github.com/putgd/put.gd-desktop/pull/3708))
- If something blocks an AppImage update, put.gd names it. ([#4648](https://github.com/putgd/put.gd-desktop/pull/4648))
- put.gd still starts at login after you replace the AppImage by hand. ([#2973](https://github.com/putgd/put.gd-desktop/pull/2973)) ([#3018](https://github.com/putgd/put.gd-desktop/pull/3018))
- Deleting the AppImage also removes its commands from `~/.local/bin`. ([#2960](https://github.com/putgd/put.gd-desktop/pull/2960))

### Known issues

- Auto-scroll can leave out or repeat rows in Dolphin when the file names differ only by a number, sometimes without a warning. Check long lists against the folder. ([#4624](https://github.com/putgd/put.gd-desktop/issues/4624))
- Scrolling captures of GNOME Terminal stop at the first screen at 125% and 150%. put.gd warns you. ([#4666](https://github.com/putgd/put.gd-desktop/issues/4666))
- Auto-scroll in LibreOffice Calc at 125% is slow and usually ends with a warning, even when every row is there. Don't select the full width of the window, or the capture stops early. ([#4650](https://github.com/putgd/put.gd-desktop/issues/4650)) ([#4657](https://github.com/putgd/put.gd-desktop/pull/4657))
- On Budgie, window captures of apps that draw their own title bar, such as Firefox, have black margins. ([#4527](https://github.com/putgd/put.gd-desktop/issues/4527))
- **Copy text** can read the letter l as the digit 1 in a terminal. Check commands before you run them. ([#4094](https://github.com/putgd/put.gd-desktop/issues/4094))
- **Copy text** can leave out a space between words in capitals, more often than in version 26.1221.9027, and sometimes after the word "I". Check the text before you use it. ([#4330](https://github.com/putgd/put.gd-desktop/issues/4330))
- Quick redact can miss private text, most often in small type or under a red spelling line. Check the picture before you share it. ([#2921](https://github.com/putgd/put.gd-desktop/issues/2921)) ([#3220](https://github.com/putgd/put.gd-desktop/issues/3220))
- With Tesseract as the text engine, Quick redact misses more private text than with PaddleOCR, and **Copy text** can leave out parts of a very large picture without a warning. Use **PaddleOCR (default)** in **Settings → Text & redaction**, and check the picture before you share it. ([#2825](https://github.com/putgd/put.gd-desktop/issues/2825)) ([#4708](https://github.com/putgd/put.gd-desktop/issues/4708))
- Pins show up in later captures and close when put.gd quits. You can open up to 12. ([#4124](https://github.com/putgd/put.gd-desktop/pull/4124))
- On KDE Plasma with Wayland, a region capture can in rare cases show put.gd's selection outline along its edges. Check the picture before you share it, and capture again if you see the outline. ([#4697](https://github.com/putgd/put.gd-desktop/issues/4697))
- On Linux Mint, KDE Plasma and Hyprland, a put.gd warning or a notification with a button can still be in a screenshot you take right after it. On Linux Mint, so can a notification with an upload link. ([#4122](https://github.com/putgd/put.gd-desktop/pull/4122)) ([#3875](https://github.com/putgd/put.gd-desktop/pull/3875))
- On Debian 13 with KDE Plasma and on Budgie, both with Wayland, selecting the "Upload complete" notification opens the page, but a browser that is minimized or hidden with **Show desktop** can stay hidden. Bring it back from the panel. ([#3692](https://github.com/putgd/put.gd-desktop/issues/3692)) ([#3627](https://github.com/putgd/put.gd-desktop/issues/3627))
- On X11 outside Linux Mint, such as KDE Plasma, GNOME and Budgie, selecting the "Upload complete" notification doesn't open the link. Select **Open** in History instead. ([#4706](https://github.com/putgd/put.gd-desktop/issues/4706))

## [26.1221.9027] - 2026-12-21

### Added

- Get short links for your public uploads. Add a service such as Bitly, TinyURL or your own Shlink server in **Settings → Shorteners**, then choose which destinations use it. The service receives the original address and can record visits. put.gd skips private uploads, encrypted links, temporary signed links, diagnostics and Proton Drive. If shortening fails, you still get the original link. ([#2790](https://github.com/putgd/put.gd-desktop/pull/2790))
- Shorten a copied link with a hotkey or from the tray and find it again in **History → Shortened links**. Choose a service for **Clipboard links** first. It receives the full address, including any access code. ([#2793](https://github.com/putgd/put.gd-desktop/pull/2793))
- Install put.gd on NixOS with the Nix flake or AppImage and use it on Hyprland or Plasma 6. ([#2751](https://github.com/putgd/put.gd-desktop/pull/2751))
- The put.gd extension now works on GNOME 51. Log out and back in after updating to load the new extension. ([#2770](https://github.com/putgd/put.gd-desktop/pull/2770))

### Changed

- Release and download links now point to the putgd organization on GitHub. ([#2781](https://github.com/putgd/put.gd-desktop/pull/2781))

### Fixed

- Before you switch to an older AppImage in **Settings → General → Updates**, put.gd copies your settings and shows where to find the copy. If the copy fails, the switch stops. If the older version overwrites your settings, [restore them by hand](https://github.com/putgd/put.gd-desktop/blob/cdfe7d7003c3d296fdbb4e31592567ccefc5049d/docs/design/configuration.md#get-your-old-settings-back). If you downgrade outside put.gd, make your own copy first. put.gd also keeps a copy before saving over a settings file it can’t read. ([#2807](https://github.com/putgd/put.gd-desktop/pull/2807))
- Scrolling capture follows text and pictures more reliably when a browser redraws them as you scroll. Fixed sidebars and chat bars are less likely to cover part of the page. ([#2653](https://github.com/putgd/put.gd-desktop/pull/2653)) ([#2661](https://github.com/putgd/put.gd-desktop/pull/2661)) ([#2663](https://github.com/putgd/put.gd-desktop/pull/2663)) ([#2667](https://github.com/putgd/put.gd-desktop/pull/2667)) ([#2673](https://github.com/putgd/put.gd-desktop/pull/2673)) ([#2688](https://github.com/putgd/put.gd-desktop/pull/2688)) ([#2735](https://github.com/putgd/put.gd-desktop/pull/2735))
- Scrolling capture checks for look-alike rows before joining parts of a table. ([#2665](https://github.com/putgd/put.gd-desktop/pull/2665)) ([#2714](https://github.com/putgd/put.gd-desktop/pull/2714)) ([#2726](https://github.com/putgd/put.gd-desktop/pull/2726))
- If scrolling capture loses the page, you can’t start **Auto-scroll**. Try scrolling back a little. If put.gd can’t find its place, select **Done** to keep the image so far. ([#2758](https://github.com/putgd/put.gd-desktop/pull/2758))
- Moving the mouse during auto-scroll hands control back to you more reliably, especially on Hyprland. On Plasma Wayland, auto-scroll is less likely to trigger pointer magnification. ([#2659](https://github.com/putgd/put.gd-desktop/pull/2659)) ([#2686](https://github.com/putgd/put.gd-desktop/pull/2686)) ([#2728](https://github.com/putgd/put.gd-desktop/pull/2728))
- Turning off notifications also silences warnings about incomplete scrolling captures. ([#2767](https://github.com/putgd/put.gd-desktop/pull/2767))
- History keeps the selected file’s details visible while they refresh. Clearing History now waits for a deletion in progress to finish writing its changes. ([#2694](https://github.com/putgd/put.gd-desktop/pull/2694)) ([#2690](https://github.com/putgd/put.gd-desktop/pull/2690))
- History and notifications show the full error message. When put.gd skips an album item, it explains why. ([#2678](https://github.com/putgd/put.gd-desktop/pull/2678)) ([#2685](https://github.com/putgd/put.gd-desktop/pull/2685))
- If the system keychain is locked, Proton Drive uploads now tell you to unlock it. ([#2772](https://github.com/putgd/put.gd-desktop/pull/2772))
- On Plasma Wayland, the AppImage tries to register the screen recorder again if KWin misses it at startup. ([#2658](https://github.com/putgd/put.gd-desktop/pull/2658))

## [26.1216.8716] - 2026-12-17

### Added

- Copy a region to the clipboard without saving or uploading it. You can also open a scrolling capture directly in the image editor. ([#2185](https://github.com/patrick-hudson/put.gd-desktop/pull/2185)) ([#2190](https://github.com/patrick-hudson/put.gd-desktop/pull/2190))
- Copy upload links as Markdown or HTML, or drag a History item into another app as a file or link. ([#2187](https://github.com/patrick-hudson/put.gd-desktop/pull/2187)) ([#2188](https://github.com/patrick-hudson/put.gd-desktop/pull/2188))
- Share several items through one link. Arrange pictures, add captions and save a draft before sharing a plain or encrypted album. ([#2217](https://github.com/patrick-hudson/put.gd-desktop/pull/2217)) ([#2220](https://github.com/patrick-hudson/put.gd-desktop/pull/2220)) ([#2300](https://github.com/patrick-hudson/put.gd-desktop/pull/2300))
- Upload to Google Cloud Storage, Google Drive, Dropbox, a self-hosted Uguu server, Catbox or Litterbox. ([#2340](https://github.com/patrick-hudson/put.gd-desktop/pull/2340)) ([#2347](https://github.com/patrick-hudson/put.gd-desktop/pull/2347)) ([#2363](https://github.com/patrick-hudson/put.gd-desktop/pull/2363)) ([#2395](https://github.com/patrick-hudson/put.gd-desktop/pull/2395)) ([#2399](https://github.com/patrick-hudson/put.gd-desktop/pull/2399))
- Upload images to Imgur through your browser. This integration can stop working without notice. Choose another destination for files that an image host cannot accept. ([#2417](https://github.com/patrick-hudson/put.gd-desktop/pull/2417)) ([#2452](https://github.com/patrick-hudson/put.gd-desktop/pull/2452)) ([#2499](https://github.com/patrick-hudson/put.gd-desktop/pull/2499))
- Draw on recordings and choose when each annotation appears. Overlapping drawings and covers have separate timeline lanes. Photos and videos can have different annotation defaults. ([#2549](https://github.com/patrick-hudson/put.gd-desktop/pull/2549)) ([#2544](https://github.com/patrick-hudson/put.gd-desktop/pull/2544)) ([#2571](https://github.com/patrick-hudson/put.gd-desktop/pull/2571))
- Upload from the Folio file manager’s context menu. ([#2356](https://github.com/patrick-hudson/put.gd-desktop/pull/2356))

### Changed

- The redesigned desktop app uses a single layout, Silver. Choose the action on the main capture button and browse History with sharper previews. ([#2611](https://github.com/patrick-hudson/put.gd-desktop/pull/2611)) ([#2563](https://github.com/patrick-hudson/put.gd-desktop/pull/2563)) ([#2565](https://github.com/patrick-hudson/put.gd-desktop/pull/2565))
- Text recognition now uses PaddleOCR by default. The bundled PP-OCRv6 Tiny model works offline from the first use. You can still choose Tesseract in Settings. ([#2605](https://github.com/patrick-hudson/put.gd-desktop/pull/2605))
- Packaged builds send an anonymous daily version count by default. Turn it off under **Settings → General → Updates → Version count** or set `PUTGD_VERSION_COUNT=0`. ([#2505](https://github.com/patrick-hudson/put.gd-desktop/pull/2505))
- The new folded P tray icon shows upload progress. Hotkeys are grouped by task. ([#2552](https://github.com/patrick-hudson/put.gd-desktop/pull/2552)) ([#2561](https://github.com/patrick-hudson/put.gd-desktop/pull/2561)) ([#2327](https://github.com/patrick-hudson/put.gd-desktop/pull/2327))
- Recording review uses hardware video decoding when available and falls back to software. ([#2502](https://github.com/patrick-hudson/put.gd-desktop/pull/2502))
- Uploads reuse connections to return links sooner. ([#2388](https://github.com/patrick-hudson/put.gd-desktop/pull/2388)) ([#2457](https://github.com/patrick-hudson/put.gd-desktop/pull/2457)) ([#2543](https://github.com/patrick-hudson/put.gd-desktop/pull/2543))

### Fixed

- Auto-scroll no longer mistakes repeating rows for the end of the page while the rows are still moving. ([#2627](https://github.com/patrick-hudson/put.gd-desktop/pull/2627))
- Auto-scroll on GNOME now recognizes its own pointer movements even when the desktop reports them a little late. ([#2636](https://github.com/patrick-hudson/put.gd-desktop/pull/2636))
- On pages with repeating rows, auto-scroll can now recognize a shorter final step and finish without skipping frames. ([#2639](https://github.com/patrick-hudson/put.gd-desktop/pull/2639))
- Auto-scroll keeps repeating rows aligned when the desktop draws one scroll movement across several frames. ([#2645](https://github.com/patrick-hudson/put.gd-desktop/pull/2645))
- On GNOME, auto-scroll can now follow repeating rows that move across both sides of the page instead of stopping early. ([#2650](https://github.com/patrick-hudson/put.gd-desktop/pull/2650))
- When another window becomes active, the native X11 region selector cancels the selection and releases the keyboard and pointer. ([#2632](https://github.com/patrick-hudson/put.gd-desktop/pull/2632))
- Scrolling captures handle dark windows and snapping video feeds more reliably, with fewer repeated input bars and gaps. ([#2440](https://github.com/patrick-hudson/put.gd-desktop/pull/2440)) ([#2460](https://github.com/patrick-hudson/put.gd-desktop/pull/2460)) ([#2516](https://github.com/patrick-hudson/put.gd-desktop/pull/2516))
- The sensitive-text check no longer treats letter-prefixed order IDs and CSV cells as phone numbers. ([#2184](https://github.com/patrick-hudson/put.gd-desktop/pull/2184))
- Encrypted links and albums are withheld over plain HTTP. Unsupported encrypted captures stop before the screen is captured. ([#2438](https://github.com/patrick-hudson/put.gd-desktop/pull/2438)) ([#2469](https://github.com/patrick-hudson/put.gd-desktop/pull/2469))
- A lost reply after a request reaches put.gd leaves its outcome marked unknown. ([#2201](https://github.com/patrick-hudson/put.gd-desktop/pull/2201))
- On Hyprland, copied links survive quitting put.gd even when the clipboard keeper starts before put.gd releases the clipboard. ([#2229](https://github.com/patrick-hudson/put.gd-desktop/pull/2229))
- Pressing Tab in History skips invisible focus stops. ([#2249](https://github.com/patrick-hudson/put.gd-desktop/pull/2249))
- AppImage installations and signed update feeds keep working after the repository move. ([#2555](https://github.com/patrick-hudson/put.gd-desktop/pull/2555)) ([#2560](https://github.com/patrick-hudson/put.gd-desktop/pull/2560))
- The AppImage includes two bounds checks for GStreamer’s H.265 parser. ([#2599](https://github.com/patrick-hudson/put.gd-desktop/pull/2599))

## [26.1201.7501] - 2026-12-01

### Added

- Add Upload encrypted with put.gd beside Upload with put.gd ([#2122](https://github.com/patrick-hudson/put.gd-desktop/pull/2122)), closes [#2119](https://github.com/patrick-hudson/put.gd-desktop/issues/2119)
- Not sensitive saves a false-alarm report for diagnostics ([#2140](https://github.com/patrick-hudson/put.gd-desktop/pull/2140)), closes [#2134](https://github.com/patrick-hudson/put.gd-desktop/issues/2134)
- Proton Drive page shows a loading strip while the helper works ([#2153](https://github.com/patrick-hudson/put.gd-desktop/pull/2153)), closes [#2149](https://github.com/patrick-hudson/put.gd-desktop/issues/2149)
- Split Settings → Capture into Capture, Save & share, and Text & redaction ([#2172](https://github.com/patrick-hudson/put.gd-desktop/pull/2172)), closes [#2151](https://github.com/patrick-hudson/put.gd-desktop/issues/2151)

### Fixed

- Promote.py --open opens the promotion pull request even when the change list is over GitHub's body limit ([#2013](https://github.com/patrick-hudson/put.gd-desktop/pull/2013)), closes [#2010](https://github.com/patrick-hudson/put.gd-desktop/issues/2010)
- The stable draft audit no longer fails on runners without libva, because its AppImage probes use AppRun's bundled libva fallback ([#2014](https://github.com/patrick-hudson/put.gd-desktop/pull/2014))
- A putgd-signer run on d69 no longer blocks a desktop lock release ([#2018](https://github.com/patrick-hudson/put.gd-desktop/pull/2018)), closes [#2015](https://github.com/patrick-hudson/put.gd-desktop/issues/2015)
- Auto-scroll measures its step size again after a first step that missed it ([#2020](https://github.com/patrick-hudson/put.gd-desktop/pull/2020)), closes [#2000](https://github.com/patrick-hudson/put.gd-desktop/issues/2000)
- Keep a flaky-test issue closed when the run predates its fix ([#2027](https://github.com/patrick-hudson/put.gd-desktop/pull/2027))
- Say what happened in tray, status and notification text ([#2033](https://github.com/patrick-hudson/put.gd-desktop/pull/2033))
- Say what failed and how to fix it in app and CLI error messages ([#2034](https://github.com/patrick-hudson/put.gd-desktop/pull/2034))
- Say what failed and how to fix it in upload destination errors ([#2035](https://github.com/patrick-hudson/put.gd-desktop/pull/2035))
- Say what failed and how to fix it in desktop and recording errors ([#2036](https://github.com/patrick-hudson/put.gd-desktop/pull/2036))
- Say what failed and how to fix it in window error messages ([#2037](https://github.com/patrick-hudson/put.gd-desktop/pull/2037))
- Keep Settings descriptions to what matters at the control ([#2040](https://github.com/patrick-hudson/put.gd-desktop/pull/2040))
- Show sizes as KB, never raw bytes or Qt's kB ([#2041](https://github.com/patrick-hudson/put.gd-desktop/pull/2041))
- Reword titles, tooltips, hints, dialogs and editor text to say less, plainly ([#2042](https://github.com/patrick-hudson/put.gd-desktop/pull/2042))
- Recording review's blur warning matches the image editor; "cancelled" default and History row hint reworded ([#2045](https://github.com/patrick-hudson/put.gd-desktop/pull/2045)), closes [#2044](https://github.com/patrick-hudson/put.gd-desktop/issues/2044)
- Retry an S3 request whose connection was never set up, so History delete stops leaving files behind ([#2052](https://github.com/patrick-hudson/put.gd-desktop/pull/2052))
- Live S3 cells name the delete's settled status and the pass and step that failed ([#2053](https://github.com/patrick-hudson/put.gd-desktop/pull/2053))
- A restored window ends saved after a rename and turning daily checks off and on ([#2058](https://github.com/patrick-hudson/put.gd-desktop/pull/2058))
- Upload an edit whose editor is slow to close after handing it off ([#2060](https://github.com/patrick-hudson/put.gd-desktop/pull/2060))
- Stop reading freed memory when a pen stroke ends ([#2068](https://github.com/patrick-hudson/put.gd-desktop/pull/2068)), closes [#2067](https://github.com/patrick-hudson/put.gd-desktop/issues/2067)
- Capture X11 scrolling at 60 frames a second, falling back to 30 when it can't keep up ([#2071](https://github.com/patrick-hudson/put.gd-desktop/pull/2071))
- Build the Arch package with GCC 16 again ([#2075](https://github.com/patrick-hudson/put.gd-desktop/pull/2075))
- Stop flagging dates with their times as phone numbers or cards ([#2078](https://github.com/patrick-hudson/put.gd-desktop/pull/2078))
- Stop warning on misread UPS tracking numbers as card numbers ([#2082](https://github.com/patrick-hudson/put.gd-desktop/pull/2082))
- Stop reading process IDs, setting counts, versions and file sizes as phone numbers ([#2083](https://github.com/patrick-hudson/put.gd-desktop/pull/2083))
- Keep the closing tray menu out of captures started from it ([#2086](https://github.com/patrick-hudson/put.gd-desktop/pull/2086)), closes [#2081](https://github.com/patrick-hudson/put.gd-desktop/issues/2081)
- Keep misread sha256sum and git log hashes from being flagged as keys ([#2090](https://github.com/patrick-hudson/put.gd-desktop/pull/2090))
- Group and alphabetize the Add destination and Storage service menus ([#2092](https://github.com/patrick-hudson/put.gd-desktop/pull/2092)), closes [#2088](https://github.com/patrick-hudson/put.gd-desktop/issues/2088)
- Retry a refused guest keychain import and keep the Proton cell's second attempt ([#2106](https://github.com/patrick-hudson/put.gd-desktop/pull/2106)), closes [#2105](https://github.com/patrick-hudson/put.gd-desktop/issues/2105)
- Ui.encryptedLinks answers a mode change only once it is saved ([#2108](https://github.com/patrick-hudson/put.gd-desktop/pull/2108)), closes [#2103](https://github.com/patrick-hudson/put.gd-desktop/issues/2103)
- Make a failed Proton guest collect once more instead of stopping the lend ([#2113](https://github.com/patrick-hudson/put.gd-desktop/pull/2113)), closes [#2111](https://github.com/patrick-hudson/put.gd-desktop/issues/2111)
- Stop Quick redact's key search rereading a long line for each run ([#2116](https://github.com/patrick-hudson/put.gd-desktop/pull/2116)), closes [#2112](https://github.com/patrick-hudson/put.gd-desktop/issues/2112)
- The wheel over a closed dropdown or number field scrolls the page instead of changing it ([#2120](https://github.com/patrick-hudson/put.gd-desktop/pull/2120))
- X11 scrolling-capture test accepts a fallback to 30 fps only when the host was busy ([#2124](https://github.com/patrick-hudson/put.gd-desktop/pull/2124)), closes [#1535](https://github.com/patrick-hudson/put.gd-desktop/issues/1535), [#2099](https://github.com/patrick-hudson/put.gd-desktop/issues/2099)
- Copy one request's several links once, as one list ([#2133](https://github.com/patrick-hudson/put.gd-desktop/pull/2133)), closes [#2127](https://github.com/patrick-hudson/put.gd-desktop/issues/2127)
- The installed package moves aside the AppImage's old menu entries that hide its own ([#2137](https://github.com/patrick-hudson/put.gd-desktop/pull/2137)), closes [#2132](https://github.com/patrick-hudson/put.gd-desktop/issues/2132)
- Hyprland right-click check finds Upload with put.gd again ([#2146](https://github.com/patrick-hudson/put.gd-desktop/pull/2146)), closes [#2144](https://github.com/patrick-hudson/put.gd-desktop/issues/2144)
- Hide Encrypted links where the destination can't encrypt ([#2147](https://github.com/patrick-hudson/put.gd-desktop/pull/2147)), closes [#2145](https://github.com/patrick-hudson/put.gd-desktop/issues/2145)
- Draw rounded box outlines at one even weight, crisp at fractional scales ([#2154](https://github.com/patrick-hudson/put.gd-desktop/pull/2154)), closes [#2150](https://github.com/patrick-hudson/put.gd-desktop/issues/2150)
- Count the recording bar's time smoothly in milliseconds ([#2159](https://github.com/patrick-hudson/put.gd-desktop/pull/2159)), closes [#2158](https://github.com/patrick-hudson/put.gd-desktop/issues/2158)

### Changed

- deps: update the AWS SDK for C++ to 1.11.937 with its CRT submodules re-pinned ([#1549](https://github.com/patrick-hudson/put.gd-desktop/pull/1549))
- deps: update the SBOM scanners to syft 1.57.2 and grype 0.122.1 ([#1550](https://github.com/patrick-hudson/put.gd-desktop/pull/1550))
- deps: update the AppImage's qtkeychain to 0.18.0, layer-shell-qt to 6.8.3 and extra-cmake-modules to 6.32.0 ([#1552](https://github.com/patrick-hudson/put.gd-desktop/pull/1552))
- deps: bump renovatebot/github-action from 46.3.12 to 46.3.15 ([#1553](https://github.com/patrick-hudson/put.gd-desktop/pull/1553))
- changelog: v26.1124.6926 ([#2016](https://github.com/patrick-hudson/put.gd-desktop/pull/2016))
- Compile the Proton helper with Bun 1.4.5 and stop it inheriting Bun switches ([#2021](https://github.com/patrick-hudson/put.gd-desktop/pull/2021)), closes [#2005](https://github.com/patrick-hudson/put.gd-desktop/issues/2005)
- deps(appimage): build the bundled FFmpeg from 9.1 to clear its critical and high CVEs ([#2049](https://github.com/patrick-hudson/put.gd-desktop/pull/2049))
- A nightly guest's retirement retried after an interrupted cleanup finishes from its own evidence ([#2055](https://github.com/patrick-hudson/put.gd-desktop/pull/2055)), closes [#1681](https://github.com/patrick-hudson/put.gd-desktop/issues/1681)
- The lab docs say a retried nightly guest retirement writes no new evidence ([#2056](https://github.com/patrick-hudson/put.gd-desktop/pull/2056))
- perf(tray): stop waiting 184 ms for a Cinnamon tray menu that's already gone ([#2094](https://github.com/patrick-hudson/put.gd-desktop/pull/2094))
- Encrypted links that only the people holding the link can open ([#2097](https://github.com/patrick-hudson/put.gd-desktop/pull/2097)), closes [#2079](https://github.com/patrick-hudson/put.gd-desktop/issues/2079)
- Encrypted links in the user guide, design and automation docs ([#2098](https://github.com/patrick-hudson/put.gd-desktop/pull/2098))
- XBackBone deletions that redirect after confirming count as removed once the link is gone ([#2101](https://github.com/patrick-hudson/put.gd-desktop/pull/2101)), closes [#2100](https://github.com/patrick-hudson/put.gd-desktop/issues/2100)
- The custom uploader guide says when a redirected deletion counts as removed ([#2102](https://github.com/patrick-hudson/put.gd-desktop/pull/2102))
- Encrypted links says it needs one passed Test upload and link, and offers the test where it's asked for ([#2125](https://github.com/patrick-hudson/put.gd-desktop/pull/2125))
- User guide leads Encrypted links with its one-test requirement ([#2128](https://github.com/patrick-hudson/put.gd-desktop/pull/2128))
- Offline S3 fixture returns an object's Content-Type, as S3 does ([#2130](https://github.com/patrick-hudson/put.gd-desktop/pull/2130))
- Upload encrypted with put.gd hides where the destination can't encrypt ([#2139](https://github.com/patrick-hudson/put.gd-desktop/pull/2139)), closes [#2136](https://github.com/patrick-hudson/put.gd-desktop/issues/2136)
- deps: Update aws/aws-sdk-cpp to v1.11.940 ([#2167](https://github.com/patrick-hudson/put.gd-desktop/pull/2167))
- deps: Update Qt (AppImage) to v6.12.1 ([#2168](https://github.com/patrick-hudson/put.gd-desktop/pull/2168))
- deps: Update tesseract-ocr/tesseract to v5.5.5 ([#2169](https://github.com/patrick-hudson/put.gd-desktop/pull/2169))
- deps: bump the github-actions group with 2 updates ([#2170](https://github.com/patrick-hudson/put.gd-desktop/pull/2170))
- A file manager removal watch stops itself once its launcher is gone ([#2174](https://github.com/patrick-hudson/put.gd-desktop/pull/2174)), closes [#2173](https://github.com/patrick-hudson/put.gd-desktop/issues/2173)

Also 51 documentation and test changes: [#2012](https://github.com/patrick-hudson/put.gd-desktop/pull/2012), [#2019](https://github.com/patrick-hudson/put.gd-desktop/pull/2019), [#2022](https://github.com/patrick-hudson/put.gd-desktop/pull/2022), [#2023](https://github.com/patrick-hudson/put.gd-desktop/pull/2023), [#2026](https://github.com/patrick-hudson/put.gd-desktop/pull/2026), [#2030](https://github.com/patrick-hudson/put.gd-desktop/pull/2030), [#2031](https://github.com/patrick-hudson/put.gd-desktop/pull/2031), [#2032](https://github.com/patrick-hudson/put.gd-desktop/pull/2032), [#2038](https://github.com/patrick-hudson/put.gd-desktop/pull/2038), [#2039](https://github.com/patrick-hudson/put.gd-desktop/pull/2039), [#2043](https://github.com/patrick-hudson/put.gd-desktop/pull/2043), [#2046](https://github.com/patrick-hudson/put.gd-desktop/pull/2046), [#2048](https://github.com/patrick-hudson/put.gd-desktop/pull/2048), [#2050](https://github.com/patrick-hudson/put.gd-desktop/pull/2050), [#2054](https://github.com/patrick-hudson/put.gd-desktop/pull/2054), [#2057](https://github.com/patrick-hudson/put.gd-desktop/pull/2057), [#2059](https://github.com/patrick-hudson/put.gd-desktop/pull/2059), [#2070](https://github.com/patrick-hudson/put.gd-desktop/pull/2070), [#2072](https://github.com/patrick-hudson/put.gd-desktop/pull/2072), [#2073](https://github.com/patrick-hudson/put.gd-desktop/pull/2073), [#2074](https://github.com/patrick-hudson/put.gd-desktop/pull/2074), [#2080](https://github.com/patrick-hudson/put.gd-desktop/pull/2080), [#2087](https://github.com/patrick-hudson/put.gd-desktop/pull/2087), [#2089](https://github.com/patrick-hudson/put.gd-desktop/pull/2089), [#2091](https://github.com/patrick-hudson/put.gd-desktop/pull/2091), [#2093](https://github.com/patrick-hudson/put.gd-desktop/pull/2093), [#2095](https://github.com/patrick-hudson/put.gd-desktop/pull/2095), [#2096](https://github.com/patrick-hudson/put.gd-desktop/pull/2096), [#2107](https://github.com/patrick-hudson/put.gd-desktop/pull/2107), [#2109](https://github.com/patrick-hudson/put.gd-desktop/pull/2109), [#2110](https://github.com/patrick-hudson/put.gd-desktop/pull/2110), [#2114](https://github.com/patrick-hudson/put.gd-desktop/pull/2114), [#2115](https://github.com/patrick-hudson/put.gd-desktop/pull/2115), [#2121](https://github.com/patrick-hudson/put.gd-desktop/pull/2121), [#2123](https://github.com/patrick-hudson/put.gd-desktop/pull/2123), [#2126](https://github.com/patrick-hudson/put.gd-desktop/pull/2126), [#2135](https://github.com/patrick-hudson/put.gd-desktop/pull/2135), [#2141](https://github.com/patrick-hudson/put.gd-desktop/pull/2141), [#2142](https://github.com/patrick-hudson/put.gd-desktop/pull/2142), [#2143](https://github.com/patrick-hudson/put.gd-desktop/pull/2143), [#2148](https://github.com/patrick-hudson/put.gd-desktop/pull/2148), [#2152](https://github.com/patrick-hudson/put.gd-desktop/pull/2152), [#2155](https://github.com/patrick-hudson/put.gd-desktop/pull/2155), [#2156](https://github.com/patrick-hudson/put.gd-desktop/pull/2156), [#2157](https://github.com/patrick-hudson/put.gd-desktop/pull/2157), [#2160](https://github.com/patrick-hudson/put.gd-desktop/pull/2160), [#2163](https://github.com/patrick-hudson/put.gd-desktop/pull/2163), [#2164](https://github.com/patrick-hudson/put.gd-desktop/pull/2164), [#2165](https://github.com/patrick-hudson/put.gd-desktop/pull/2165), [#2166](https://github.com/patrick-hudson/put.gd-desktop/pull/2166), [#2171](https://github.com/patrick-hudson/put.gd-desktop/pull/2171).

## [26.1124.6926] - 2026-11-24

New places to upload, an optional check that looks for passwords, keys and card numbers before an image uploads, styled screenshots, text reading in more languages, and many reliability fixes. The AppImage's bundled FFmpeg moves to 9.0.2.

### Added

- **SFTP:** upload to your own server over SSH, signing in with a password or a key file.
- **Nextcloud:** sign in through your browser, upload to a folder of your files, and copy a public share link when the server allows one.
- **WebDAV:** upload to a folder on any WebDAV server. The link is the file's address, or a public address you set that serves the same folder.
- **Cloudflare R2** is its own destination type, including tokens scoped to one bucket.
- **Custom HTTP uploader:** send captures to your own endpoint, or import a ShareX `.sxcu` file.
- **Expiring links:** S3 links can expire, and S3 and B2 links can be renewed from History.
- **Sensitive text check** (off by default): before a capture, clipboard image or image file uploads, put.gd looks for card numbers, keys and tokens, email addresses, phone numbers, IP addresses, your username and name, and your own words or patterns. Each kind is Off, Warn or Redact automatically. A warning on a single image offers **Redact and upload**, **Open in editor** (when the image can be edited), **Upload anyway** and **Cancel**. The user guide lists which uploads are checked.
- **Quick redact** covers connection-string passwords, secret-named values, passwords in flags, labels and diffs, webhooks, two-factor secrets, QR codes that hold a secret, many more providers' keys, and your own list.
- **Capture style** (off by default): a backdrop, padding, rounded corners and a shadow, with a dark grey gradient, Amber, Paper, Clear and Custom looks and a Style tool in the editor.
- **Text in other scripts:** with no language set, text recognition can detect Chinese, Russian and other supported non-Latin scripts and read them again in their own language, when that language's data is installed.
- **Unhinged mode** (off by default): text recognition, recording and History thumbnails may use every processor core.
- **Scrolling capture:** capture a page taller than the screen, scrolled by you or by put.gd's auto-scroll.
- **Capture:** one monitor, a delay, and Repeat last region.
- **Copy text and QR codes:** copy text from a screen region, select and copy text in the editor, use History's **Copy text** on local images, read QR codes in a capture, and **Show QR code** for a share link.
- **Editor:** step numbers, pen, ellipse, line, pixelate and Copy image. Highlight keeps text readable on light and dark pages and snaps to words and lines.
- **Recording:** microphone audio, click highlights, cutting out the middle of a recording, a filmstrip in review, and single-window recording on KDE and GNOME Wayland without the portal chooser.
- **Desktops and packages:** Budgie on Wayland, Hyprland (tested on Omarchy), a Fedora 45 RPM and Arch Linux packages from a signed pacman repository.
- **Updates:** the AppImage updates itself with put.gd's own zsync client, downloading from pkg.put.gd first.

### Changed

- The tray menu and action bar have a new layout, and the tray shows capture, processing and upload stages.
- History is refined, and an upload whose share link didn't finish can be completed in one click.
- Settings keeps errors in its own error log and saves one request at a time.
- Small Proton Drive uploads with a share link are much faster, and large B2 files send up to four parts at once.
- **Retry deletion** in History carries on from a stopped deletion's saved progress, and leaves files alone that a newer deletion has taken over.
- Text recognition uses up to eight cores and reads faint lines a second time.
- GNOME 50 setup finishes with one logout.

### Fixed

- The recorder no longer gets stuck when a recording's PipeWire screen share is lost. If the share can't be recovered, put.gd opens the partial recording in review when it can finish the clip, and otherwise reports an error.
- An accepted region is kept when the capture helper is slow to exit, on X11 and Wayland.
- Scrolling capture fixes several stitching faults (stray lines, white patches over text, frames placed a table short), keeps a playing video as it first appeared while following the page, and handles sticky headers and pinned side columns. Moving the mouse pauses auto-scroll.
- An incomplete reply from a custom HTTP uploader no longer causes an automatic second upload. Slow S3 and B2 uploads use progress-based timeouts instead of a fixed request deadline, and an unclear S3 multipart completion is checked instead of resent.
- Uploads with an unknown outcome are listed under Failed uploads and stay unknown when a resend fails.
- S3 deletion works on Garage and on R2 with a bucket-scoped token. S3 settings refuse a Region the SDK can't use and an Endpoint with a path.
- Proton recovers when KDE's keyring fails a new helper's first read.
- Quitting stops waiting deletions instead of waiting for the server.
- Long tooltips and file names stay readable, and failure notices no longer come back from notification servers that keep them.

### Security

- The AppImage updates its bundled FFmpeg from 7.1.5 to 9.0.2, which clears the scanner's fixed critical and high FFmpeg findings reported against 26.1105.3906 ([#1309](https://github.com/patrick-hudson/put.gd-desktop/issues/1309)). It is built without network protocols, reading and writing local files only.
- A token from a `.sxcu` address stays out of thumbnail URLs and error messages, and Test upload and link no longer keeps its signed link.
- The Proton Drive helper is still built with Bun 1.4.4. Bun's HTTP/3 advisory GHSA-p268-p2w7-qr8x is accepted for this release because HTTP/3 is off by default when put.gd launches the helper. A move to Bun 1.4.5 is planned ([#2005](https://github.com/patrick-hudson/put.gd-desktop/issues/2005)).

### Known limitations

- The sensitive text check covers only text put.gd can read; very small, faint or low-contrast text can be missed.
- On a page in a script you haven't chosen, the check can mistake text for a key.
- On Fedora GNOME the image editor occasionally closes by itself as it opens; open it again.
- GNOME 50 still needs the put.gd Shell extension, and Fedora recording still needs extra encoder packages.

## [26.1105.3906] - 2026-11-05

The first stable release of put.gd for Linux: screenshots and screen recordings that upload to your own storage and leave a shareable link on your clipboard.

### Added

- **Capture:** a region, the active window or the whole desktop, from the main window, the tray menu or a keyboard shortcut you can change.
- **Region selection:** the desktop stays live while you drag. A setting freezes the screen first if you prefer.
- **Image editor:** crop, add arrows and text, and redact private details. Nothing uploads until you choose Upload.
- **Screen recording:** record a region, with pause and resume, then trim it and add timed blur or solid covers. Export MP4 or WebM with system audio, or a silent GIF or animated WebP.
- **Storage:** Amazon S3, Cloudflare R2 and other S3-compatible services, plus Backblaze B2. Large files upload in parts and several uploads can run at once, with live progress.
- **Proton Drive (experimental):** save privately or share through Proton Drive. This is a third-party integration, and its links open a share page rather than the image itself.
- **File managers:** right-click files or folders and choose Upload with put.gd.
- **History:** search past captures in a list or gallery, copy a link again, or reopen a saved image to edit it.
- **Appearance:** System, Dark and Light themes.
- **Credentials:** saved in your system keychain. The configuration file only stores references to them.
- **Install:** a one-line installer that verifies its download, with DEB packages for Ubuntu 24.04, Linux Mint 22, Ubuntu and Kubuntu 26.04 and Debian 13, an RPM for Fedora 44, and an AppImage for Aurora and other distributions with glibc 2.39 or newer.
- **Updates:** a daily check. DEB and RPM installs update from the signed repository at pkg.put.gd, and AppImage updates are offered in the app.
- **Desktops:** Cinnamon on X11, GNOME 50 on Wayland, and KDE Plasma on Wayland or X11.
- **Scripting and agents:** `putgd-cli` controls the running app, and an optional MCP helper gives agents capture, editing, recording, uploads and History.
- **Troubleshooting:** persistent logs, crash records, and a diagnostics package you can save locally or upload to one of your destinations.

### Changed

For anyone moving from the nightly builds:

- Versions are now calendar based: `YY.MDD.N`.
- put.gd now uses less memory while idle, and its region picker opens faster on Cinnamon, GNOME and KDE.
- The AppImage now bundles Qt 6.12.

### Known limitations

- **Monitors:** capture across monitors with different scaling, rotated monitors and unplugging a monitor mid-capture haven't been tested on real hardware.
- **KDE Plasma on X11:** tested less than Plasma on Wayland.
- **Software stores:** installing through a graphical software store isn't tested. Use the installer, `apt` or `dnf`.
- **Right-click upload:** in Thunar it's under Send To. With the AppImage, Files and Caja list it under Scripts.
- **Cinnamon tray:** the tray icon can show a placeholder image for a few seconds after put.gd starts. It recovers by itself.
- **GNOME 50:** needs the put.gd Shell extension. After installing a DEB or RPM, log out and back in, then enable it. The AppImage needs the matching extension installed separately; see the [GNOME desktop notes](docs/desktops/gnome.md).
- **Fedora recording:** needs extra encoder packages. See the [recording guide](docs/design/recording.md).

[27.101.13331]: https://github.com/putgd/put.gd-desktop/compare/v26.1221.9027...v27.101.13331
[26.1221.9027]: https://github.com/putgd/put.gd-desktop/compare/v26.1216.8716...v26.1221.9027
[26.1216.8716]: https://github.com/patrick-hudson/put.gd-desktop/compare/v26.1201.7501...v26.1216.8716
[26.1201.7501]: https://github.com/patrick-hudson/put.gd-desktop/compare/v26.1124.6926...v26.1201.7501
[26.1124.6926]: https://github.com/patrick-hudson/put.gd-desktop/compare/v26.1105.3906...v26.1124.6926
[26.1105.3906]: https://github.com/patrick-hudson/put.gd-desktop/releases/tag/v26.1105.3906
