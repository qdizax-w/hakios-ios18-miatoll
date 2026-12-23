# miatoll: Redmi Note 9S / 9 Pro / 9 Pro Max / Note 10 Lite, POCO M2 Pro (SM7125)

**Started on a phone on 22 December 2026** (Redmi Note 9 Pro, `joyeuse`, from RAM with `fastboot boot`): the loader, the
kernel on one core with its timer on interrupt 19, the temperature sensors, and the way back to the loader. Not tried yet:
more cores, the keys, the clocks, the storage. The iOS 16.5 port that does run on this phone is the branch `hakios`
of this fork with [hakios-sm7125](https://github.com/qdizax-w/hakios-sm7125); the addresses below that are not in the
device tree are from it.

| | |
| --- | --- |
| Described, with a driver in this kernel | cores and their clocks (OSM), interrupt controller, virtual timer on interrupt 19, PMIC arbiter, power and volume keys, RTC, temperature sensors, UFS controller, the firmware's framebuffer |
| Not described on purpose | the pins: this SoC has them in separate tiles, the drivers take one address |
| Carried over from `hakios`, started with an argument | touch (`ft8756=1` Huaxing panel, `nt36675=1` Tianma), backlight (`backlight=2`, the PM6150L's WLED), battery (`qg=1 charge=1`), torch (`torch=3`), vibration (`aw8624=5`), the audio DSP and the speaker (`adsp=1 sound=4`), Wi-Fi (`modem=1 wifi=1`), GPU (`a618=8`). `firmware/miatoll/fw/` has their files |
| Still to be carried over | USB network |

The kernel never writes the storage: `board.dts` names no `storage { }`. The loader does, whatever `bench` says of itself: its
log goes raw into the partition `logdump`, unless it is built with `-DLOADER_LOG_IN_RAM`, as here. The payload is at `0xB0000000` in this phone's UEFI, so
the loader is built with `BOARD=miatoll arch/arm64/boot/build.sh`, which takes both from `loader.cflags` here, as
`.github/workflows/miatoll.yml` does. (Without them it writes that partition, and gives the kernel 832 MB less RAM.)

## iOS 18

Seen in QEMU (Cortex-A76, which has no pointer authentication either) on 22 December 2026, with this kernel and the restore
ramdisk of iOS 18.7.8 (22H352, iPhone XR), made into a root by `darwin/tools/ramdisk-root.py`:

- its dyld and libSystem run its programs: `/bin/expr 6 * 7` says 42;
- its launchd, as the first process, goes through its boot tasks and starts services. The ramdisk's `driverkitd` then
  ends the run ("environment where driverkitd is unavailable"): this kernel has no DriverKit.

On the phone the same day, from RAM: that launchd (without the ramdisk's restore, imaging and DriverKit services) and
three jobs of its: `expr` says 42, `cat` the version file (18.7.8, 22H352), `mount` the root. No panic in 60 seconds.

The whole system followed the same night (22H352's rootfs and cryptexes through `darwin/tools/mkimage26.py --prune`, 3.1 GB, in
RAM): the home screen, drawn by the processor, with `launchd_unsecure_cache=1 island=0 ipc_opted_out=1 cpus=8 cpufreq=1`.

Later the same day, on the phone, each seen in a run's log or a picture of its screen (`bootcpu=7`):

| | |
| --- | --- |
| Works | touch, battery, the GPU (`a618=8`), the wallpaper gallery, dark and tinted icons (Calendar's too); Control Center's brightness slider and flashlight; Notes and its widget; Wi-Fi (`modem=1 wifi=1 ufs=2`, tried with `if_attach_nx=3`): Settings' list of networks, a WPA2 network joined there with its passphrase typed, or from the small image's `fw/network`, Safari's pages over it |
| Reaches the hardware without an error | sound (`adsp=1 adsp_after=15 sound=4`): the amplifier starts and stops with what iOS plays |
| Works with Metal (`metal=1`) | iOS 18's own wallpaper on the home and the lock screen, moving; Pride and Unity in the gallery, Pride set as the wallpaper |
| Not there | recovery from a GPU hang; Bluetooth; the camera |

iOS 18's libsystem_kernel wants version 18 of Skywalk's channel layout, this kernel has 19: a kernel for it is built with
`KCONFIG_FRAGMENTS="darwin ios18"` (without that `rapportd` dies at every start).

Metal is Arcturus Engine built for this phone's Adreno 618 (`DARWIN_BOARD=miatoll darwin/userland/arcturus.sh`, tested with
`make test A618=1` in `graphics/arcturus`). The screen, icons and widgets stay on OpenGL ES (freedreno's): Metal is shown to
the wallpapers and to installed apps only, `metal_procs=NAME,...` adds a program and `metal_only=NAME,...` leaves all but its own out.
