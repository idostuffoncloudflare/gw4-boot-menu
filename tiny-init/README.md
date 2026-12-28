# tiny-init

An init of 65 KB between the kernel and AsteroidOS, instead of the boot menu,
Magisk and Android's first-stage init. It maps the partitions listed in
`/.asteroid/map` with the device mapper, mounts them, passes on the Wi-Fi module
(`/overlay.d/sbin/kmod-ifxdhd.ko`) and starts `/system/bin/init` (fresh-stage1)
of the root. If a step fails, the watch restarts.

- As `/.asteroid/init` in the ramdisk, the boot menu starts the slot `asteroid`
  with it. One UI starts as before.
- As `/init`, it starts AsteroidOS alone.

`map.example` is a watch without One UI: "system" in super (layout of One UI 6
IYI1) and all of userdata are one disk; vendor, product and odm stay. **Check the
numbers against your own super (`lpdump`): writing a root there deletes One UI and
all data.** AsteroidOS then also needs the part of One UI's system that its
Android container uses, as `/usr/share/fresh-android/system.img`. It is
Samsung's, so it is not published here.

Tested on one SM-R890, both ways.
