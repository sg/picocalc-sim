# picocalc-sim

A PicoCalc simulator/emulator for Linux and Windows that runs the same UF2 files you
would drop on the Pico's BOOTSEL drive or put in uf2loader's `pico1-apps` or `pico2-apps` folder. 
It emulates the RP2350 or RP2040 instruction by instruction, with the
PicoCalc's LCD, keyboard controller, SD card, audio circuit and PSRAM attached to its pins, so
the simulator should reproduce how the firmware would run on the real hardware.

Boards: **Raspberry Pi Pico 2**, **Pico 2 W** and **Pimoroni Pico Plus 2 / 2 W** (16 MB flash,
8 MB PSRAM), and the RP2040 **Raspberry Pi Pico** and **Pico W**, which need the RP2040's boot ROM
(see [RP2040 boards](#rp2040-boards)). On the W boards the CYW43439 radio is emulated too: firmware
scans, joins a virtual access point and reaches the network through a router built into the
emulator (see [WiFi](#wifi)).

## Running firmware

```sh
./picocalc-sim picocalc-app.uf2
```

A UF2 on the command line is written into flash as BOOTSEL's drive would write it, then the board
boots. Without one, the board boots whatever its flash already holds, like switching the PicoCalc
on. The board is taken from the image's binary info (`pico2`, `pico2_w`,
`pimoroni_pico_plus2_w_rp2350`, `pico`, `pico_w`); passing the `--board <board-name>` option overrides it. When 
a board isn't specified in either, the application uses the board it last ran (see [Settings file](#settings-file)), and otherwise
`pico2`.

An ELF file from a build works in place of its UF2 (`./picocalc-sim build/picocalc-app.elf`): its
loadable segments are written as picotool writes them, into the partition the UF2 would go to, or
into RAM for a `no_flash` build. Its function names then appear in picocalc-sim's messages about
faults and lockups, such as `core 0 locked up: undefined instruction at pc=100001e2
(stop_here+0x2)`, and in the [Debugger](#debugger), until another image is written. A UF2 takes its
names from the ELF file the build writes beside it (`app.elf` for `app.uf2`), provided that file
holds the same image, and `--symbols FILE` gives them for an app that uf2loader installs from the SD
card.

In the window, Machine › Flash NAME again (Ctrl+F12) writes the UF2 given on the command line, or
the last one flashed from the menu or dropped on the window, again from its file, as after
rebuilding it. With Machine › Flash it again when it changes (`--watch`), picocalc-sim looks at the
file twice a second and flashes it once a build has finished rewriting it, saying so over the LCD.
A UF2 that lacks some of the blocks its own block counts call for, as one still being written does,
is refused there and by Flash UF2 or ELF.

Each board's flash persists in `~/.local/share/picocalc-sim/BOARD.flash` (`--flash FILE` to choose,
`--flash none` to keep it only in memory until picocalc-sim exits, `--erase-flash` to start blank).
The SD card is loaded from `~/.local/share/picocalc-sim/sd.img` if it exists, or `--card IMAGE`:

```sh
./picocalc-sim-mkcard ~/.local/share/picocalc-sim/sd.img path/to/sd_files
```

On Windows that folder is `%LOCALAPPDATA%\picocalc-sim`. `picocalc-sim.exe` is a Windows GUI program:
open it by double-clicking in Explorer, or drop a UF2 onto it, and only its window appears. A Command Prompt or PowerShell neither
waits for a windowed program nor shows what it prints, so `picocalc-sim-console.exe` is the same
program built for a console, for headless runs, `--console` and picocalc-sim's messages.
`picocalc-sim-mkcard.exe` is a console program as well:

```bat
mkdir %LOCALAPPDATA%\picocalc-sim
picocalc-sim-mkcard.exe %LOCALAPPDATA%\picocalc-sim\sd.img path\to\sd_files
picocalc-sim-console.exe pcsh-pico2w-v0.1.2.uf2
```

`picocalc-sim-mkcard IMAGE [-s MB] [-l LABEL] [DIR...]` formats an MBR/FAT32 card (512 MB by
default) and copies the contents of each specified directory to the root of the image. Files the firmware writes persist in the
image.

### RP2040 boards

The RP2040 runs its own boot ROM, which reads boot2 from flash, checks it, and runs it to set up
the flash for execute-in-place; firmware also calls the ROM for flash writes, memory copies and
all of its floating-point maths. Raspberry Pi publishes the exact ROM of each chip revision, but
its floating-point code is licensed only for use on an RP2040, so it is not included here.
Download `b2.elf` (the revision in current Picos) from
[the pico-bootrom-rp2040 releases](https://github.com/raspberrypi/pico-bootrom-rp2040/releases)
and either save it as `~/.local/share/picocalc-sim/rp2040-rom.elf` or pass it each time:

```sh
./picocalc-sim --rom b2.elf picocalc-app.uf2
```

A 16 KB raw image of the ROM (`rp2040-rom.bin`, or a dump made with
`picotool save -r 0x0 0x4000`) works too.

### RP2350 boot ROM

The RP2350 ROMs are BSD-3 licensed so the A4 and A2 releases are built into picocalc-sim, from
[roms/rp2350](roms/rp2350), and A4 is the default. Specifying `--rp2350-rom <A2|A4|stand-in>`, or the RP2350 ROM field in
Settings, picks another: `A2`, `A4`, `stand-in` for picocalc-sim's own stand-in for the ROM (see
[How it works](#how-it-works)), or the path of another `bootrom-combined.bin` from Raspberry Pi's
[releases](https://github.com/raspberrypi/pico-bootrom-rp2350/releases).

```sh
./picocalc-sim --rp2350-rom A2 picocalc-app.uf2
```

Images in flash or RAM and uf2loader work on it. Its USB boot (which the BOOTSEL button, a reboot
into BOOTSEL and an empty flash all lead to) runs in Non-secure state as on the chip, and the host 
operating system enumerates it as the RP2350 Boot device and mounts its drive, onto which Flash UF2 then
copies an image for the ROM to write (see [USB](#usb)). picocalc-sim's menu bar and title will indicate BOOTSEL
while it runs, and F12 resets the board. The emulated chip becomes the "stepping" the ROM was built 
for: an A2 with the A2 ROM, and an A3 with the A3 or A4 ROM, since A4 changed only the ROM. So
`--rp2350-rom A2` is how to try firmware on an A2, such as the Pimoroni Pico Plus 2 W boards
that have one. The A2 has erratum RP2350-E9: a pin with its pull-down on and its input buffer
enabled stays high once something has driven it high and let go, as the leakage of the buffer
holds it at about 2.1 V against the pull-down; turning the buffer off lets it fall.

### uf2loader

pelrun's [uf2loader](https://github.com/pelrun/uf2loader) works as it does on a real PicoCalc:

```sh
mkdir -p sd_files/pico2-apps
cp BOOT2350.uf2 sd_files/BOOT2350.UF2
cp picocalc-app.uf2 another-app.uf2 sd_files/pico2-apps/
./picocalc-sim-mkcard ~/.local/share/picocalc-sim/sd.img sd_files
./picocalc-sim --board pico2 bootloader_pico2.uf2
```

With no app in flash the loader opens its menu; choosing a UF2 flashes it into the app partition and
boots it. Later runs (`./picocalc-sim` with no UF2) boot the app directly. On RP2350 boards an app's
UF2 or ELF file given on the command line, or dropped on the window, also goes into the app partition
and leaves the loader in place, as copying it to a Pico 2's BOOTSEL drive does. On the Pico and Pico W
it replaces the boot stage uf2loader puts at the start of flash, as on a real board, so the app starts
without the loader until `bootloader_pico.uf2` is written again. For the menu instead, choose
Machine › Restart + F1, which holds F1 for the first 3 seconds after power-on. By hand, hold
F1 (or Up) while choosing Machine › Restart (power cycle), as when switching the PicoCalc on with it
held, or press F12 and hold F1 straight after; held before F12, the key reaches the running app, not
the loader. The RP2040 build works the same way, with `BOOT2040.UF2`, a `pico1-apps` folder
and `--board pico bootloader_pico.uf2`.

BlairLeduc's [PicoCalc shell](https://github.com/BlairLeduc/picocalc-shell) takes the uf2loader menu's place
on RP2350 boards: rename the card's `BOOT2350.UF2` to `BOOT2350.ORG`, copy the shell there as
`BOOT2350.UF2`, and type an app's name at its prompt to flash it from `pico2-apps` and boot it.

A UF2 for RAM rather than flash (such as `BOOT2350.UF2` itself) is loaded into SRAM after
power-on, as BOOTSEL's drive would, and the board resets into it.

### WiFi

The W boards' firmware sees an emulated CYW43439 that answers the SDK's driver as the real chip does, from
the firmware download onwards. Behind it is a private network the emulator routes for:

| Address | What it is |
| --- | --- |
| 10.0.2.15 | the PicoCalc, handed out by DHCP just as a WiFi access point would |
| 10.0.2.2 | the gateway, which is the host: a connection to 10.0.2.2:PORT reaches the host's 127.0.0.1:PORT |
| 10.0.2.3 | DNS, answered from the host's own resolver |

Without `--wifi-ap`, a scan finds one network, `PicoCalc-Sim`, and any network name and password
the firmware tries will join, so settings already saved on a card just work. With
`--wifi-ap SSID[:PASSWORD]` (repeat it for more), only those networks exist and a join behaves as
on real hardware: a wrong password fails authentication and an unknown name is not found. A
network given without a password is open. These are provided so that firmware apps can be tested 
to confirm that they will work properly when trying to connect to a real Wifi AP from the PicoCalc 
device.

TCP and UDP from the firmware go out through ordinary sockets on the host, as from behind a home
router. Pings to 10.0.2.2 and 10.0.2.3 are always answered. Pings beyond need unprivileged ICMP
sockets, which macOS allows and Linux allows when `net.ipv4.ping_group_range` covers your group
(the default on Ubuntu, Debian and Fedora desktops). Windows sends them through its ICMP helper,
which any user may use.

Nothing outside can reach the firmware unless a port is forwarded. `--forward 2121:21` makes
127.0.0.1:2121 reach the firmware's port 21; `--forward *:2121:21` or `--forward ADDR:2121:21`
opens it to other machines too (Windows Defender Firewall asks first). Forwarding port 21 also
handles FTP's passive mode, so running an FTP server app works from an ordinary client:

```sh
./picocalc-sim --forward 2121:21 picocalc-ftpserver.uf2
ftp -p 127.0.0.1 2121
```

`--no-wifi` leaves the radio out, as if it never answered. `PICOCALC_SIM_WIFI_DEBUG=1` logs the
driver's ioctls, the chip's events and every bus command.

### USB

`--usb`, or selecting "USB cable plugged into emulated host" in Settings, connects the board's USB port to a
USB host emulated inside picocalc-sim. The computer picocalc-sim runs on does not see the device;
[USB/IP](#usbip) gives it to that computer's own USB stack.
This USB "cable" emulates VBUS (power), which the board senses (GPIO24 on the Pico, Pico 2 and Pimoroni Plus 2, the
radio's WL_GPIO2 on the W boards). When the firmware connects its USB device, the host waits for the
connection to settle, resets the port and enumerates the device as Linux does: it reads the device,
configuration and string descriptors, gives the device an address and sets its configuration. It
logs what it found and then keeps the bus awake with a start-of-frame packet every millisecond:

```
usb: 2e8a:000f "RP2350 Boot" from "Raspberry Pi", serial "E3502C418F3B1D5A", USB 2.10; interfaces 0 mass storage, 1 vendor-specific
```

The above log entry indicates Raspberry Pi's RP2350 ROM in BOOTSEL. the RP2040's ROM gives `2e8a:0003 "RP2 Boot"`, and
firmware built with the SDK's USB stdio gives its CDC serial port. A device that disconnects, as
across a reset, is enumerated again when it reconnects. A device that is slow to answer as it
starts, such as MicroPython formatting its flash on first boot, is retried as Linux would, up to 8
times. The cable can be plugged and unplugged while the firmware runs, from Settings or a script's
`usb on` and `usb off`. `PICOCALC_SIM_USB_DEBUG=1` logs each request and each packet on the serial
port, with the emulated time.

`--usb-console` plugs the cable in and makes the terminal picocalc-sim runs in a serial terminal on
the firmware's USB serial port, the CDC ACM interface that the SDK's USB stdio, TinyUSB's CDC class
and MicroPython present. The host opens the port as Linux does when a program opens it: 115200
baud, 8N1, then DTR and RTS, which the SDK's USB stdio waits for before it sends anything. What the
firmware sends is printed, and what is typed goes to it key by key and unechoed, since the firmware
echoes it. Ctrl+C goes to the firmware. Ctrl+] quits picocalc-sim. Input piped in rather than typed
waits for the port to open, and output to a file or pipe loses its carriage returns:

```sh
./picocalc-sim --usb-console RPI_PICO2-20260824-v1.29.0.uf2
>>> print(6*7)
42
```

In the picocalc-sim application, Debug › Terminal › USB serial port (or `--terminal usb`) opens the
same terminal beside the LCD, the window widening to make room for it, and works on Windows too,
where `picocalc-sim.exe` has no console. It is an 80 by 24 VT100 screen with 2000 lines of history, colours, and the cursor
keys, editing keys and cursor position reports that line editors and full-screen programs use.
Clicking it gives it the keyboard, so keys go to the firmware's serial port rather than the PicoCalc
keyboard, until the LCD is clicked. Dragging the mouse over the text selects it; a double click
selects a word, a triple click a line, and Shift+click extends the selection. Ctrl+Shift+C, or Copy
in the right-click menu, copies the selection, joining lines the terminal wrapped at 80 columns.
Ctrl+C always goes to the firmware. A middle click types the last text selected, as on X11. Paste
(Ctrl+Shift+V) types the clipboard, each line ended with Enter, and the Copy button takes everything
the terminal holds. Typing clears the selection and scrolls to the end.
It says when the cable is unplugged, with a button to plug it in, or when the firmware has no
serial port. Closing it drops DTR, as closing a terminal program does.

A script's `usb send TEXT` sends text to the port, with C escapes (`\r` for Enter). With no terminal
on it the port stays closed, as on a computer with no terminal program open. Firmware that puts its
console on UART0 instead, as the PicoCalc's PicoMite build does for the PicoCalc's own USB-C serial
port, prints nothing here; see [UART](#uart).

A drive on the device, a mass storage interface such as the BOOTSEL drive of Raspberry Pi's boot
ROMs, is mounted as an OS would mount it: the host asks what it is, waits for it to be ready, reads
its capacity and FAT volume, and logs the volume's label and INFO_UF2.TXT:

```
usb: drive "RP2350" (RPI RP2350, 128 MB), INFO_UF2.TXT "UF2 Bootloader v1.1; Model: Raspberry Pi RP2350; Board-ID: RP2350"
```

While it is mounted, Flash UF2 or ELF and dropping a firmware file on the window copy the file onto
it, as dragging it onto the drive on a computer would, and the boot ROM writes the flash itself and
restarts into it. An ELF file is made into UF2 blocks first, as `picotool uf2 convert` makes them.
A script's `usb copy FILE` does the same once the drive has mounted. A UF2 the ROM does not take,
such as one built for the other chip, leaves it in BOOTSEL, and the host says so. Without a mounted
drive, Flash UF2 or ELF writes the flash directly as before. The ROMs' PICOBOOT interface goes unused
here; over USB/IP it is picotool's.

#### USB/IP

`--usbip [ADDR:]PORT`, or the USB/IP field in Settings, exports the device to a computer's own USB
stack over the network, as Linux's usbipd does: on that computer, `usbip attach -r HOST -b 1-1`
(on Linux, as root and with the vhci-hcd module loaded; on Windows, with usbip-win2) and its drivers
take the device as if it were plugged in, for picotool, a serial terminal or the file manager to
use. It listens on 127.0.0.1 unless ADDR is given (`*` for every interface), and plugs the cable
in:

```sh
./picocalc-sim --flash none --erase-flash --usbip 3240
sudo modprobe vhci-hcd
sudo usbip --tcp-port 3240 attach -r 127.0.0.1 -b 1-1
```

`usbip list -r HOST` shows what is exported, and needs no root. The host on the cable stays the
device's host: it keeps the bus awake and runs each URB the computer sends as transactions on the
emulated bus, and does itself what Linux's server does itself, setting configurations and
interfaces, clearing halts and resetting the device, so the data toggles stay in step. On import it
resets the device so that it starts afresh for the computer, and its own serial port and drive
stand aside until the computer lets go, when the device is enumerated again for them. A device that
disconnects, as one restarting into a new UF2 does, ends the import as unplugging it would; the
computer then attaches again. One computer at a time can have it, isochronous transfers are not
carried, and `PICOCALC_SIM_USB_DEBUG=1` logs each URB.

Attached to Linux 6.8 this way, the Pico 2's and Pico's boot ROMs mount as drives that a UF2 can be
copied onto, picotool reads and loads them over PICOBOOT and sends running firmware back to
BOOTSEL, and `tests/usbserial` appears as `/dev/ttyACM0`.

### UART

UART0 is the PicoCalc's USB-C serial port, where ClockworkPi's PicoMite build puts its console.
Debug › Terminal › UART0 (USB-C port) or UART1 (or `--terminal uart0`, `--terminal uart1`) shows a
terminal on that UART beside the LCD, as a terminal program on a computer connected to the port
would. The tabs at the top of the terminal switch between the USB serial port and the two UARTs.
Each keeps its own history, and the USB serial port stays open while the terminal is shown,
whichever tab is selected. The line above the screen gives the baud rate and format the firmware set,
such as `UART0 at 115200 baud, 8N1`.

What is typed goes to the firmware one character time apart at that rate, as from a USB-serial
adapter set to match it, so firmware that does not read its UART in time loses characters to
overrun as it would on the board. Everything the firmware sends on a UART reaches its terminal,
including what it printed before the terminal was shown, each byte once its stop bit has left the
pin rather than when the firmware puts it in the FIFO. `--console` prints UART0 to the terminal
picocalc-sim runs in, and a script's `uart0 send TEXT` and `uart1 send TEXT` send text to a UART,
with the C escapes `usb send` takes.

```sh
./picocalc-sim --terminal uart0 PicoMite_PICORP2350_V6.00.02RC23.uf2
```

`--uart0-tcp [ADDR:]PORT` and `--uart1-tcp [ADDR:]PORT`, or the UART0 on TCP and UART1 on TCP fields
in Settings, put a TCP server on the far end of a UART in place of a USB-serial adapter, for a
terminal program on this computer or another: PuTTY with the Raw connection type, Tera Term's TCP/IP
with the Other service, or `nc`. It listens on 127.0.0.1 unless ADDR is given (`*` for all
interfaces). What the program sends arrives at the UART's baud rate as typing in the terminal does,
so the program's own XMODEM can move files, such as to PicoMite's XMODEM RECEIVE, and it gets what
the firmware sends as well as the window's terminal does. One program at a time can connect, and it
stays connected while the PicoCalc restarts or is switched off, as an adapter's cable would. The
server sends raw bytes, with no Telnet negotiation.

```sh
./picocalc-sim --uart0-tcp 4000 PicoMite_PICORP2350_V6.00.02RC23.uf2
nc 127.0.0.1 4000
```

### GDB

`--gdb [ADDR:]PORT`, or the GDB server field in Settings, puts a GDB server where a debug probe on
the Pico's SWD pins, with OpenOCD behind it, would be. GDB built for Arm (`gdb-multiarch` or
`arm-none-eabi-gdb`), or an IDE that runs it, connects with `target remote :PORT`, which halts both
cores. The server listens on 127.0.0.1 unless ADDR is given (`*` for all interfaces). Each core is a
thread, core 0 thread 1 and core 1 thread 2, and they halt and run together. Breakpoints,
watchpoints (`watch`, `rwatch` and `awatch`), stepping, Ctrl+C, the registers (on the RP2350 the
FPU's and the Secure and Non-secure stack pointers too), memory as the selected core sees it, its
SIO and PPB included, and `load`, which writes an ELF file into flash, all work. A watchpoint stops
the core once the instruction that made the access has finished, as the chip's own watchpoints do,
and GDB then steps one more instruction before it shows the old and new values. `monitor reset halt` resets
the chip as the reset button does and halts both cores at the boot ROM's first instruction, and
`monitor reset` lets it run on. `monitor` also takes the [stop commands](#breakpoints-and-stops),
such as `monitor break f_write if r2 > 512`, `monitor on fault`, `monitor on sd-write log`,
`monitor stops` or `monitor events`. A breakpoint set with `monitor break` decides for itself
whether to halt, and GDB, which does not know of it, reports the halt as a SIGTRAP. GDB shows the
registers it read before a reset until `maintenance flush register-cache` (`flushregs` in older
versions). While GDB is connected a BKPT instruction halts the core at the BKPT, as a probe does,
rather than raising a HardFault; `set $pc = $pc + 2` moves past it. GDB stays connected while the
PicoCalc restarts, and the menu bar says when GDB has the machine halted.

```sh
./picocalc-sim --gdb 3333 build/app.elf
arm-none-eabi-gdb build/app.elf -ex "target remote :3333"
```

#### A session with the test program

`tests/gdb/gdb-pico2.elf`, in the source tree, counts in a loop until a debugger sets `release`,
then prints it and stops at a BKPT. This session has GDB load it into empty flash and debug it:

```sh
./picocalc-sim --board pico2 --gdb 3333 --flash none --terminal uart0
gdb-multiarch tests/gdb/gdb-pico2.elf
```

`--flash none` keeps the flash in memory, so `load` leaves the board's flash file, and whatever
uf2loader and apps it holds, as they were. `--terminal uart0` shows what the program prints. The
comments say what GDB shows:

```
(gdb) target remote :3333            # both cores halt in the boot ROM; info threads lists them
(gdb) load                           # writes the ELF into flash
(gdb) monitor reset halt             # resets, and halts at the boot ROM's first instruction
(gdb) maintenance flush register-cache
(gdb) break count
(gdb) continue                       # the boot ROM boots the program: Breakpoint 1, ... in count ()
(gdb) bt                             # count () called from main ()
(gdb) x/dw &counter                  # 0, and 1 after another continue
(gdb) stepi
(gdb) info registers pc sp lr
(gdb) thread 2                       # core 1, still waiting in the boot ROM
(gdb) thread 1
(gdb) delete
(gdb) watch {unsigned}&counter       # Hardware watchpoint 2
(gdb) continue                       # Old value = 0, New value = 1, back in main ()
(gdb) delete
(gdb) continue                       # then Ctrl+C a few seconds later: SIGINT ... in sleep_until ()
(gdb) set {unsigned}&release = 42
(gdb) continue                       # the terminal shows GDB TEST RELEASED 42; GDB stops at the BKPT
(gdb) set $pc = $pc + 2              # steps past the BKPT
(gdb) detach                         # the program runs on and prints GDB TEST DONE
```

The test program keeps its function names but has no debug information, which is why it takes
`x/dw &counter` and `set {unsigned}&release = 42`. A program built with debug information takes
`p counter` and `set var release = 42`, and `list`, `next` and `step` work through its source. GDB
is not told that the cores run on after `monitor reset`, so `monitor reset halt` followed by
`continue` is the pair to use.

#### Firmware run from a UF2

A UF2 holds what a build puts in flash, without its symbols; the ELF file the same build writes
beside it holds them. GDB needs only the ELF, for function names, types and line numbers, while the
PicoCalc runs the UF2 as it normally would: given on the command line, installed from uf2loader's
menu, or already in flash. There is no `load`:

```sh
./picocalc-sim --board pico2 --gdb 3333
gdb-multiarch build/app.elf -ex "target remote :3333"
```

The ELF has to come from the same build as the UF2, as any change moves the addresses. Apps that
uf2loader installs run at the addresses they were built for: on the RP2350 the boot ROM maps the app
partition to 0x10000000, and on the RP2040 apps sit at the start of flash. `load` writes flash as a
probe does, taking the ELF's addresses as flash offsets without that mapping, so with uf2loader in
flash it would write the app over the loader; install apps through its menu instead. With no ELF at
all, GDB still connects and works at the instruction level: `x/8i $pc`, the registers, `break
*ADDRESS`, `stepi`, and memory and peripheral registers, which show what a firmware is waiting on.

### Debugger

Debug › Debugger opens a window on the machine that needs no toolchain or GDB: the code each core is
running, disassembled as objdump writes it, the registers, memory, and how each peripheral is set
up. Opening it only watches: the machine runs on, the window reads it ten times a second, and a BKPT
raises a HardFault as it does with nothing attached. Halt (F5), Step (F11), Step over (F10), Step
out (Shift+F11) or setting a breakpoint or a stop makes the window the machine's debugger, as GDB is
once it connects, so a BKPT halts the machine instead. Detach, or closing the window, clears the
window's breakpoints and stops and lets the machine run. Symbols loads the firmware's ELF file for
its function and variable names, as for an app that uf2loader installed from the SD card; they stay
until another image is written, through restarts that write the same one again.

The window keeps its breakpoints, stops and watches for each firmware in `debugger.ini` in the
[data folder](#settings-file), under an ELF file loaded with Symbols..., or else the ELF file the
names came from or the UF2 or ELF file last written. That file must describe the code running from
flash: once uf2loader has started an app from the SD card, or an app it installed in an earlier run
boots, the uf2loader file written does not, and the window says they are not kept until the app's
ELF file is loaded. Opening the window, or a different firmware's names arriving while it is open,
sets them as they were when that firmware was last debugged, in place of the window's own; a
firmware with nothing saved keeps what the window has, and saves it once it changes. Detach and
closing the window leave the saved set as it was. Whenever the names change, as when a new build is
flashed, each breakpoint and data watch works out its address again from the name or expression it
was set with, so a breakpoint on a function follows it to wherever the new build put it.

- **Code**: the instructions around the selected core's pc, with function names when an ELF file was
  loaded, the function each branch goes to and the value each literal load reads. Clicking left of
  an address sets or clears a breakpoint, shown as a dot, a diamond for one that only logs, or a
  ring for one that is turned off. Right-clicking a line offers a breakpoint with a condition or
  message, Run to here and Show in memory. The box above takes an [address](#breakpoints-and-stops),
  such as `main+0x10` or `10000234`, and Follow pc keeps the pc in view. The registers beside the
  code are highlighted where the last step or run changed them, and while the machine is halted a
  double-click changes one. Step over runs a call (BL or BLX) through to its return on the core
  shown, even one that recurses and comes back to the same instruction deeper down first. Under the
  registers, while the machine is halted, Calls lists the calls that led to the pc, innermost first,
  down to `main`. They are found from each function's instructions and the ELF file's call frame
  information or, in code with no names such as a UF2 with no ELF file or the boot ROM, guessed from
  return addresses on the stack, which are shown greyed with a question mark. A line marks where an
  exception interrupted the call below it. Clicking a call shows its code, with the instruction it
  returns to marked. Step out runs until the function the core is in returns to its caller, in the
  caller's frame. Where the callers are guessed at, it runs to the first of them, which is not
  always where the function returns.
- **Memory**: 16 bytes a line as the selected core sees it, its SIO and PPB included. Reading
  memory here changes nothing in the machine: a peripheral register whose read would take something
  from it, such as a FIFO or a spinlock, shows as ?? instead. Clicking a byte changes it, except in
  flash, which changes only when a UF2 is flashed, and right-clicking it sets a watch on its writes
  or adds it to Watch. The box above takes an address, such as `20000000` or `&counter`.
- **Peripherals**: a view each for the cores (mode, stacks, pending and active exceptions, SysTick
  and the fault registers), interrupts, GPIO, UART, SPI, I2C, PIO (with each state machine's
  program disassembled), DMA, PWM, timers, clocks, resets, the watchdog, SIO, ADC and USB, decoded
  into rates, pins and modes. PIO state machines, DMA channels and PWM slices that are still as
  reset are left out.
- **Breakpoints**: every breakpoint and stop the window has set, each with a box that turns it off
  and on, the core it applies to and how many times it was hit; a form above the list to add one;
  and Events below it, the hits in order with the emulated time of each. Double-clicking an event
  shows its code, and right-clicking it offers the memory it touched as well.
- **Watch**: [expressions](#breakpoints-and-stops), such as `counter`, `r0` or `*(sp + 8)`, read ten
  times a second as the selected core sees them, each shown in decimal and hex or as hex, decimal,
  signed, a character, a float or the string it points to. A value that changed stands out: while
  running, for a second after it changed; while halted, if the last step or run changed it.
  Double-clicking a value changes it, a register only while the machine is halted. Right-clicking a
  row offers a data watch that halts or logs when the value changes, a graph of its last minute,
  and the value's place in Memory.
- **Profile**: where the cores spend their time. Start records which instruction each core is
  running at moments spread over emulated time, a sample every 100 us unless another interval is
  chosen, until Stop. The moments vary a little around the interval, so that they do not keep step
  with anything the firmware does on a timer, and the instruction recorded is the one running at
  that moment, however long it takes. The machine runs exactly as it does without the profiler, a
  few percent slower, or up to half as slow again with callers every 10 us. Closing the window stops
  sampling that it started and keeps the samples. The functions are listed by their share of the
  time sampled on the core shown, with the emulated time that share comes to; clicking a column
  sorts by it, and clicking a function shows its instruction with the most samples in Code, which
  shows each instruction's share while there are samples. With callers records the calls that led to
  each sample too, found as Calls finds them, and adds a column for the time spent in the function
  or in anything it had called, a function that calls itself counted once. A core asleep in WFI or
  WFE counts at that instruction, so time spent waiting shows where the firmware waits. An interrupt
  handler's time is its own, and is not counted for what it interrupted. Code with no names, such as
  a UF2 with no ELF file or the boot ROM, is listed by address, 256 bytes to a row, and gets its
  names once Symbols loads them. Save writes the whole list and the instructions with the most
  samples to a text file. Save callers writes each run of calls and how many samples found it, a
  line each with the functions joined by semicolons, which flame graph tools such as speedscope and
  flamegraph.pl read.
- **History**: the instructions each core ran last, so that after a halt, a fault or a stop, the
  code that led there can be read. Start records every instruction both cores run, until Stop, and
  the list shows the last 2,000 the selected core ran, the newest at the bottom, with their
  functions. Instructions that ran several times in a row, as a loop's do, are listed once with a
  bar beside them and the number of times below, and a loop inside another gets a second bar.
  Between the instructions stand notes: an exception or interrupt taken and returned from, a reset
  of the core, a restart of the machine, and where recording was off. Double-clicking an instruction
  shows it in Code. About a million straight runs of code are kept for each core, a run being the
  instructions from one branch taken to the next, and a loop of any number of turns takes the room
  of one turn, so the list usually reaches back millions of instructions and through a wait loop
  much further; the oldest are dropped. Save writes everything kept to a text file as the list shows
  it, which can be hundreds of megabytes after code that seldom repeats, and Save in full writes
  each core's last million instructions one to a line, loops written out, for comparing two runs.
  The machine runs exactly as it does without history, but slower: about a third slower in a tight
  loop, and a little over half as fast in code that goes many ways, as an interpreter's does.
  Closing the window stops recording that it started and keeps what was recorded.

#### Breakpoints and stops

A **code breakpoint** halts a core before it runs the instruction at an address. It can have a
condition, an expression that must not be 0 for it to halt, such as `r2 > 512` or
`counter == 30`. Instead of halting, it can log a message and let the firmware run on, with
values in braces: `wrote {r2} bytes to {r1:s}` gives r2 in decimal and the string that r1 points
to (`{r2:x}` is hex, `{r2:d}` signed, `{r0:c}` a character and `{s0:f}` a float). Translated code keeps running
between breakpoints, so they cost nothing until one is reached.

Besides breakpoints on code, the machine can halt, or only log, when one of these happens:

- **Data watch**: a core or a DMA channel writes or reads (or either) the bytes of a variable from
  the ELF file, which is watched over its whole size, or at an address, which is watched over 4
  bytes unless a length is given. A watch can wait for a write that changes the value, or for the
  watched bytes (4 at most) to hold a given value. A core stops just after the instruction that
  made the access, and the status line says who made it, from where, and the old and new values,
  such as `core 0 wrote 4 bytes at 200007e8 (counter): 00000013 -> 00000014, by 100001e6
  (count+0x6)`.
- **SD card write** or **read**: the card is written or read, at any block or within the blocks
  given. Block numbers count from the start of the card, so the FAT and directory blocks show
  which file a firmware is changing.
- **Network connect**: the firmware opens a TCP connection to the host and port given, either one
  left out for any. A host is an IP address or a name the firmware looked up, which also matches
  names ending in it: `example.com` matches `www.example.com`.
- **Fault**: a core takes a fault, saying which (a BusFault escalated to HardFault, for one) and
  why, or locks up.
- **Stack overflow**: a core's stack pointer goes below the lowest address of its stack, which on
  the device usually just overwrites whatever lies below. With the firmware's names loaded the
  lowest addresses are the ones it was linked with, `__StackBottom` for core 0 and
  `__StackOneBottom` for core 1, which the Pico SDK sets from `PICO_STACK_SIZE` and
  `PICO_CORE1_STACK_SIZE`; otherwise, or for a stack placed elsewhere, give the address and the
  core. It reports the instruction that took the stack pointer below, or the exception whose saved
  registers did, such as `core 0's stack overflowed: sp went to 200817f0, 16 bytes below its lowest
  address 20081800, by 100001e0 (descend)`, and reports again only once the stack has come back and
  overflowed anew; the list shows how far below each core has been. It watches the main stack, so
  the stacks an RTOS gives its tasks are not covered.
- **Null pointer**: something outside the boot ROM reads or writes in the first 4 KB of memory.
  Address 0 is the boot ROM, so on the device reading through a null pointer returns ROM bytes
  rather than faulting. Reads of the ROM's header at `10` to `1f`, which is how firmware finds the
  ROM's functions, are left out, as is everything the ROM's own code reads, so a null pointer handed
  to the ROM's `memcpy` is not seen. The boot ROM's code runs more slowly while this stop is set,
  which firmware on the Pico that uses the ROM's floating point will show.

Any of them can be kept to one core, can let a number of hits go by before it acts, can take
itself away once it has halted or logged, and can be turned off and on again.

Conditions, messages, the boxes that take an address and the commands below take expressions,
which work as in C on unsigned 32-bit values: `+ - * / % << >> & | ^ ~ ! && || == != < <= > >=`
and parentheses; register names as the register list gives them (`r0` to `r12`, `sp`, `lr`, `pc`,
`xpsr`, `s0` and so on); `core`, the core's number; `*x`, the word at x; and `byte(x)`, `half(x)`
and `word(x)`. A variable's name stands for its value, read at its size when that is 1, 2 or 4
bytes, and `&name` for its address; a function's name gives its address, as does the name of an
array or any other variable of another size. Numbers are decimal unless they start with `0x`,
except where an address is asked for (the boxes above Code and Memory, `break`, `clear`, `watch`,
`unwatch`, `debug write` and `debug dump`), where a bare number is hex as the window shows addresses: there
`20000818`, `&counter`, `main+0x10`, `sp` and `*ptr` are all addresses, and `counter` alone is the
address that counter holds. Comparisons are unsigned, so a test for a negative value is written as
`r0 >= 0x80000000`. Names other than registers need the firmware's symbols from its ELF file,
which `symbols FILE` loads.

A stop that is set to log adds a line to Events and lets the firmware run on. A stop on anything
other than a core's own access (a DMA channel's access, the SD card, the network or a lockup)
halts the machine within a microsecond of emulated time, so the code shown may be up to a few
hundred instructions past the moment of the event. Memory in the same 64 KB as a data watch is
reached by a slower path while the watch is set, and translated code is thrown away when a watch is
set or cleared, so firmware may run more slowly while watched.

An SD card write stop and a code breakpoint catch different moments of a file write. The stop
watches the card itself: it fires when a 512-byte block reaches the card, which tells you what
actually changed on the card, but file libraries such as FatFs keep data in memory and send it
later, so a block may arrive at `f_sync` or `f_close` rather than at the app's `f_write`. A code
breakpoint on the write function (`f_write`, say) stops at the call itself, with its arguments in
the registers, but needs the firmware loaded from its ELF file for the function's name. A network
connect stop is similar: it fires when the firmware's TCP connection request leaves the emulated
WiFi chip, after the app's own connect call; a breakpoint on that call stops at the call.

The window, the script's `debug` commands and GDB's `monitor` share these commands:

```
break ADDRESS [if CONDITION] [log [MESSAGE]]
watch VARIABLE|ADDRESS [LENGTH] [write|read|access] [changes|=VALUE]
on sd-write|sd-read [FIRST [LAST]]
on net-connect [HOST][:PORT]
on fault
on stack-overflow [LOWEST ADDRESS]
on null-pointer
```

each followed by any of `log`, `halt`, `once`, `disabled`, `after HITS` and, except for the SD card
and network, `core 0` or `core 1`; and

```
clear ADDRESS|all        unwatch VARIABLE|ADDRESS|all
off sd-write|sd-read|net-connect|fault|stack-overflow|null-pointer|all
remove N                 enable N|all           disable N|all
stops                    events [FILE]          symbols [FILE]
print MESSAGE            backtrace [CORE]
profile start [calls] [every MICROSECONDS]      profile stop
profile [FUNCTIONS]      profile write FILE     profile folded FILE
profile clear
history on               history off            history clear
history [INSTRUCTIONS] [core 0|1] [write FILE | full FILE]
```

A condition runs on to the next of those words, and a breakpoint's `log` takes the rest of the line
as its message, as in `break f_write if r2 > 512 core 0 log wrote {r2} bytes`. `after 10` lets ten
hits go by, each still counted, before the stop acts. `stops` lists the stops, numbered for
`remove`, `enable` and `disable`, with their hits; `events` lists the events, or writes them to
FILE. `symbols FILE` loads an ELF file's names as the window's Symbols does, and `symbols` alone
says where the names come from, and whether the code running from flash is not the image last
written, as when a loader has started an app. `print` gives a message with values in braces, as a
breakpoint logs it, as core 0 has them now: `print counter {counter}, at {&counter:x}`. `backtrace`,
or `bt`, lists the calls as the window's Calls does, for core 0 or the core given, while the machine
is halted.

`profile start` takes samples as the window's Profile tab does, every 100 us of emulated time or
every so many microseconds, and with `calls` records the callers of each. `profile stop` ends it and
keeps the samples, which a later `profile start` adds to unless it asks for another interval or for
callers where there were none, which clears them, as `profile clear` does. `profile` lists each
core's 20 functions with the most time, or as many as given, `profile write FILE` writes them all
with each core's 40 instructions that have the most samples, and `profile folded FILE` writes the
samples with their callers for a flame graph. A headless run can profile a firmware from its first
instruction:

```
debug profile start calls
wait 10000
debug profile write profile.txt
debug profile folded profile.folded
quit
```

`history on` records every instruction each core runs, as the window's History tab does, and
`history off` stops and keeps what was recorded until `history clear`. `history` lists the last 20
instructions each core ran, or as many as given, for both cores or the one given, the newest last:

```
core 0, the newest last; 1523 instructions are kept:
     10000318  mov r0, r5                     (loop_calls+0x6)
     1000031a  bl 0x1000030e                  (loop_calls+0x8)
|    1000030e  adds r0, #3                    (leaf)
|    10000310  bx lr                          (leaf+0x2)
|    1000031e  mov r5, r0                     (loop_calls+0xc)
|    10000320  subs r4, #1                    (loop_calls+0xe)
|    10000322  bne.n 0x10000318               (loop_calls+0x10)
|    10000318  mov r0, r5                     (loop_calls+0x6)
|    1000031a  bl 0x1000030e                  (loop_calls+0x8)
^    ran 4 times
     1000030e  adds r0, #3                    (leaf)
     -- SysTick taken (exception 15) --
     10000208  ldr r2, [pc, #8]               (isr_systick)
```

The lines with a bar ran one after another as many times as the line below them says, and are
counted that many times in the number kept. A listing that starts inside such a stretch says that
it started before the first line. A script's log takes the last 16 KB of a listing, about 250
lines, and GDB's console the last 3.8 KB, so a longer one goes to a file: with `write FILE` at the
end the listing is written to the file instead, and is of everything kept unless a number is
given, which for code that seldom repeats can come to hundreds of megabytes. With `full FILE` the
file gets one instruction to a line with nothing counted, each core's last million unless a number
is given, so that `diff` can compare two runs. To see what led to a fault, record up to it:

```
debug history on
debug on fault
debug wait 60000
debug history 5000 core 0 write before-fault.txt
quit
```

The window and GDB can be attached together. Either one halts and runs both cores, each keeps its
own breakpoints, and the machine runs again only when the last of them detaches.

### SD card files

SD card › Files opens a window on the files in a card image: the card in the slot, or the last one
inserted, or another opened with Open image. It lists one folder at a time with sizes and dates. A
double-click or Enter opens a folder, and Up or Backspace goes back. Ctrl+click and Shift+click
select more than one entry. Copy to a folder copies what is selected out to a folder on the
computer. Add files, Add a folder, or dropping files and folders on the window, copies them into the
folder shown, after asking before replacing anything of the same name. New folder, Rename (F2) and
Delete (Del) do what they say, and a right-click on an entry offers the same.

While the PicoCalc is on with the card in its slot, the window only reads it: the firmware keeps
parts of the card's FAT in its own memory, and a change made under it would be lost, or would damage
the card, when the firmware next writes. Eject from the PicoCalc lets the window change it, and Insert
in the PicoCalc puts it back. Refresh shows what the firmware has written since, as far as it has
written it out to the card.

New image makes a card as `picocalc-sim-mkcard` does, from 64 MB to 32 GB, with a label and,
if a folder is chosen, that folder's contents on its root.

### Sound

Sound is what the mainboard's audio circuit makes of GP26 (left) and GP27 (right): per its
schematic, an RC low-pass at about 24 kHz and a coupling capacitor that takes off the DC, ahead of
the volume control, headphone jack and speakers. Whatever drives the pins is heard: the PWM block
(as a DAC on a fast carrier, or as a tone generator), a PIO program, or the CPU toggling them. The
window plays it about 50 ms behind the emulation; `--volume PCT` sets the loudness and `--mute`
leaves it out. `--wav FILE` records it in emulated time as 48 kHz stereo, so an unthrottled run
writes the same file every time:

```sh
PICOCALC_SIM_STOP_AT_MS=5000 ./picocalc-sim --headless --unthrottled --flash none --wav out.wav fw.uf2
```

### Keys

The PC keyboard maps onto the PicoCalc's keys. Keys the PicoCalc lacks are sent as the Shift
chords its keyboard controller uses for them:

| PC key | Sent as |
| --- | --- |
| PgUp / PgDn | Shift+Up / Shift+Down |
| Home / End | Shift+Tab / Shift+Del |
| Insert | Shift+Enter |
| Pause | Shift+Esc (Brk) |
| F6-F10 | Shift+F1-F5 |
| **F11** | screenshot of the LCD, into the screenshot folder; **Shift+F11** copies the LCD to the clipboard, **Ctrl+Shift+F11** starts or stops recording it as a GIF, **Ctrl+F11** shows the LCD alone or the menus again (emulator only) |
| **F12** | the Pico's reset; **Shift+F12** resets into BOOTSEL; **Ctrl+F12** flashes the UF2 again from its file |

Drop a UF2 or ELF file on the window to flash it, or a `.img` file to insert it as the SD card (files
dropped on the [SD card files](#sd-card-files) window go onto the card instead). Holding a
key currently does not auto-repeat, as on the real keyboard. Key mapping assumes a US layout. On Windows,
characters that Remote Desktop and similar tools send as Unicode rather than as keys are typed with
the PicoCalc keys for them. When the
firmware or Machine › Power OFF powers the PicoCalc off, Power ON or any key powers it back on,
with every device starting afresh as at a restart; that key is not typed. A key held while the machine restarts
is still down as it powers on. Keys go to the PicoCalc except while one of picocalc-sim's own text
fields has them.

### Menus and settings

The window's menu bar covers what the options below set at launch, so most of them can be changed
without quitting:

- **Machine**: Restart (power cycle), which switches the whole PicoCalc off and on; Restart + F1,
  the same with F1 held for the first 3 emulated seconds, for a boot loader's menu; Push RESET btn
  (F12), the Pico's own reset, which leaves the keyboard controller, LCD and card as they are; Push
  BOOTSEL btn (Shift+F12), that reset with the Pico's BOOTSEL button held; Power OFF, which reads
  Power ON while the PicoCalc is off; Flash UF2 or ELF (as BOOTSEL's drive would), Flash NAME again
  (Ctrl+F12) and Flash it again when it changes (see [Running firmware](#running-firmware)), Erase
  flash and restart, Settings, and Quit.
- **SD card**: insert an image, or eject the one in the slot. A card has to be ejected before
  another goes in, as the firmware may still hold the old card's tables. Files opens the
  [SD card files](#sd-card-files) window.
- **Sound**: mute, volume, and recording to a WAV file from now on.
- **View**: window scale from 1x to 4x in half steps, screenshot (F11), copy screen (Shift+F11),
  record GIF (Ctrl+Shift+F11), screen only (Ctrl+F11), which leaves out the menu bar and terminal so
  the window is the LCD alone and a right-click on it brings up the menus, and always on top. The
  LCD fills the window as it is resized: at a whole multiple of its 320 pixels each LCD pixel is a
  square of screen pixels, and at any other size SDL's pixel-art scaling keeps every LCD pixel the
  same size, blending only the screen pixel where two meet (SDL's software renderer, used where
  there is no GPU, has no such scaling and draws some LCD pixels a screen pixel wider than others).
  A screenshot is saved as `picocalc-DATE-TIME-N.png`, and a notice over the LCD gives its file name
  and full path for a few seconds, or why it could not be saved. Copy screen puts the same 320x320
  image on the clipboard as PNG and BMP, for pasting into a document or image editor; on Windows
  programs get the BMP. Record GIF saves `picocalc-DATE-TIME-N.gif` in the same folder when it is
  stopped, or when the machine restarts or quits. It looks at the LCD every 20 ms of emulated time
  and keeps a frame whenever it has changed, so the GIF plays at the PicoCalc's own pace however
  fast the emulation ran, and `--gif FILE` does the same from the command line, headless too. A
  frame whose changed pixels hold more than 255 colours, such as a photo or the panel's power-on
  noise, keeps fewer bits of each colour.
- **Debug**: the [Debugger](#debugger), a log of picocalc-sim's messages, and the terminal on the
  USB serial port, UART0 or UART1 (see [USB](#usb) and [UART](#uart)).

Settings, the Log, Keyboard and About open in windows of their own that stay above the PicoCalc's,
beside it where the screen has room, so they are as big as they need to be at any scale. Settings
has the board, the RP2040 and RP2350 boot ROMs, where the flash is kept, fast transfers, tracing,
the radio, access points and port forwards, which take effect at the next restart, and throttling,
the UART0 console, the UARTs' TCP servers, the GDB server, the USB cable, the battery and how long it lasts, sound
and the screenshot folder, which take effect at once.
Restart is the PicoCalc's power switch: each board's flash keeps what it holds (one board's flash is
not another's, as if the Pico were swapped), and the UF2, `--erase-flash`, `--wav` and `--gif` from
the command line apply only to the first start. If the machine cannot start (e.g., a missing boot
ROM or a port already in use) the window shows why and waits for the settings to be fixed.

### Settings file

What is changed in the window is saved to `settings.ini` in the data folder
(`~/.local/share/picocalc-sim`, or `%LOCALAPPDATA%\picocalc-sim` on Windows) and used at its next
launch, along with the board it last ran and the card last inserted or ejected. Each line is a long
option without its dashes, so the file can be edited by hand:

```ini
board = pico2_w
card = /home/me/cards/lua.img
wifi-ap = HomeNet:secret123
forward = 2121:21
volume = 30
mute = off
scale = 3
```

The keys are `board`, `rom`, `rp2350-rom` (`A4`, `A2`, `stand-in` or a file), `flash` (a file,
`none` or `default`), `card` (an image or `none`), `fast`, `protection`, `unthrottled`, `trace`, `console`,
`no-wifi`, `wifi-ap` and `forward` (repeated for each), `usb`, `terminal` (`usb`, `uart0`, `uart1`
or `off`), `usbip`, `uart0-tcp`, `uart1-tcp`, `gdb`, `watch`, `battery`, `charging`, `battery-life`,
`volume`, `mute`, `scale`, `screen-only`, `always-on-top`, `lcd-warn-only`, `kbd-firmware`, `card-busy` and
`screenshot-dir`; switches take `on`
or `off`. An option given on the command line wins for that run and is not written to the file
unless it is then changed in the window; the board is the exception, as the one last run is always
kept. picocalc-sim rewrites the file as settings change, keeping keys it does not know but not
comments. Headless runs ignore it, so scripts and CI see only their own options. The
[Debugger](#debugger) keeps each firmware's breakpoints, stops and watches beside it in
`debugger.ini`, as the commands that set them.

### Options

| Option | Effect |
| --- | --- |
| `-b`, `--board NAME` | `pico2`, `pico2_w`, `pimoroni_pico_plus2_w`, `pimoroni_pico_plus2`, `pico` or `pico_w` |
| `--rom FILE` | the RP2040 boot ROM, as an ELF file or a 16 KB image (see [RP2040 boards](#rp2040-boards)) |
| `--rp2350-rom A4\|A2\|stand-in\|FILE` | the RP2350 boot ROM, which also makes the chip the stepping it was built for: Raspberry Pi's A4 (the default) or A2, built in, picocalc-sim's stand-in, or a file (see [RP2350 boot ROM](#rp2350-boot-rom)) |
| `-f`, `--flash FILE` | flash image to use and keep |
| `--watch` | in the window, flash the UF2 again whenever its file changes, as after a rebuild |
| `-c`, `--card IMAGE` / `--no-card` | SD card image, or an empty slot |
| `--card-busy MS[:EVERY]` | have the card busy for MS milliseconds of emulated time after every EVERY blocks written (default 100) |
| `--console` | print UART0 output, as a serial adapter on the PicoCalc's header would show |
| `--fast` | SPI, I2C and UART transfers complete instantly |
| `--protection` | enforce the RP2350's stack limits, privilege and MPUs (see [How it works](#how-it-works)), which slows firmware that uses them |
| `--lcd-warn-only` | keep an LCD transfer that starts under 40 ns after chip select went high, and only log it |
| `--unthrottled` | run as fast as the host allows instead of at device speed |
| `--battery PCT`, `--charging` | what the keyboard controller reports |
| `--kbd-firmware 1.2\|1.4\|1.6\|1.7\|jcs` | the keyboard controller's firmware (default 1.6; see [How it works](#how-it-works)) |
| `--battery-life MINUTES` | emulated minutes a full battery lasts, and an empty one takes to charge; 0, the default, keeps the level where it is set |
| `--scale N` | window scale, 1 to 8 in any step such as 1.5 (default 2) |
| `--screen-only` | a window of the LCD alone, without the menu bar or terminal; a right-click on it brings up the menus |
| `--always-on-top` | keep the window above other windows |
| `--volume PCT` / `--mute` | loudness of the window's sound (default 50), or none |
| `--wav FILE` | record the sound as a 48 kHz stereo WAV, in emulated time |
| `--gif FILE` | record the LCD as an animated GIF, in emulated time |
| `--wifi-ap SSID[:PASSWORD]` | a virtual access point (repeatable); without one, any network joins |
| `--forward [ADDR:]HOSTPORT:PORT` | let host connections to HOSTPORT reach the firmware's TCP PORT (repeatable) |
| `--no-wifi` | leave the W boards' radio out |
| `--usb` | plug the board's USB port into a host that enumerates the firmware's device (see [USB](#usb)) |
| `--usb-console` | `--usb`, with the terminal on the firmware's USB serial port; Ctrl+] quits |
| `--terminal PORT` | in the window, a terminal beside the LCD on `usb`, `uart0` or `uart1` (see [UART](#uart)) |
| `--usb-terminal` | `--terminal usb` |
| `--usbip [ADDR:]PORT` | `--usb`, with the device exported over USB/IP for `usbip attach -r HOST -b 1-1` |
| `--uart0-tcp [ADDR:]PORT` / `--uart1-tcp [ADDR:]PORT` | a TCP server on the UART's far end for a terminal program (see [UART](#uart)) |
| `--gdb [ADDR:]PORT` | a GDB server, as a debug probe on the Pico would give (see [GDB](#gdb)) |
| `--symbols FILE` | the [Debugger](#debugger)'s names for the firmware from an ELF file, such as an app that uf2loader installs |
| `--trace` | log faults, unknown ROM calls and bus errors, and dump the cores on exit |

### Scripts and headless runs

`--headless --script FILE` drives the keyboard from a file and saves PNGs of the panel; it needs
no display, so it works in CI. `scripts/pcsh-smoke.pcs` is an example:

```
wait 2500
type lua\n
type print(sys.totalMemory())\n
wait 1000
key brk
screenshot out.png
quit 0
```

`type` takes the rest of the line with C escapes and holds Shift wherever the PicoCalc needs it.
`key` takes chords such as `ctrl+alt+del`, `shift+up`, `brk` or `f6`, held for 30 ms or for the
milliseconds given after the chord (`key a 1000` holds A long enough to repeat). `restart` stops the
machine and starts it again as a fresh launch with the same options would, so the UF2 given on
the command line is written again and the card stays in the slot (unlike the menu's Restart).
`card eject` takes the SD card out of its slot and `card insert IMAGE` puts one in, both while the
machine runs. `pin GPIO 0`, `pin GPIO 1` and `pin GPIO z` drive a pin low or high from outside the
chip, or stop driving it; an ADC channel whose pin is driven reads as that rail. `usb on` and
`usb off` plug the USB cable in and pull it out, `usb send TEXT` sends text (with
`type`'s escapes, plus `\r`) to the firmware's USB serial port, which `--usb-console` opens, and
`usb copy FILE` copies a UF2 onto a boot ROM's drive once it is mounted. `flash FILE` flashes a UF2
as dropping it on the window does. `uart0 send TEXT` and `uart1 send TEXT` send text to a UART at
its baud rate. `quit N` sets the exit code.

`debug` does what the [Debugger](#debugger) window does: `debug halt`, `debug run` and `debug
detach`; `debug step`, `debug over` and `debug out`, with the core (0 unless given); `debug write
ADDRESS VALUE`, which writes VALUE (decimal, or hex after 0x) as a 32-bit word at an address such as
`&counter`; `debug set PLACE [=] VALUE`, which gives a register, a variable or memory such as `*ptr`
or `byte(x)` the value of an expression, as in `debug set counter = 0` or `debug set pc 0xf0000000`;
`debug wait MS`, which waits up to that long (5000 ms unless given) for the machine to halt; and
`debug dump FILE [ADDRESS LENGTH]`, which saves what the window shows as text, with that much memory
as well. The [breakpoint and stop commands](#breakpoints-and-stops) follow `debug` too, as in `debug
break count if counter == 30`, `debug watch counter 4 write log` or `debug on sd-write`; `debug
print`, `debug backtrace`, `debug stops`, `debug profile` or `debug history` with no file, and
`debug events` or `debug symbols` with no file, write to the log. Addresses, and the places and
values `debug set` takes, are expressions as that section describes, so `&counter` is the
variable's address and `counter` its value. A command that cannot be done is logged with its line
number.

## How it works

```
 firmware UF2 ──> flash (QMI, ATRANS)             SD card image   LCD panel   keyboard
                     │                                 │             │           │
 emu/  Cortex-M33 x2 ─ bus ─ SIO/GPIO coprocessor   PL022 SPI ─ pins ─ PL022/PIO  DW I2C
        FPU, DCP       │     timers, watchdog       PIO, DMA                       │
                       │     clocks, PLLs, resets    PWM, UART                      │
                    boot ROM or stand-in   PIO gSPI ─ CYW43439 (emu/cyw43.c)       │
                                                         │ Ethernet frames         │
 sim/net/       DHCP, DNS, UDP and ping NAT; TCP ends at lwIP, relayed to host sockets
 sim/devices/   SD card (SPI mode)   ST7365P LCD controller   STM32 keyboard/battery controller
                audio filters on GP26/GP27 ─> SDL sound, WAV file
                ESP-PSRAM64H PSRAM on GP2-5 and GP20/21
 frontend/      SDL3 window with Dear ImGui menus | headless + scripts + PNG
```

- **CPU.** Both Cortex-M33 cores are interpreted: ARMv8-M Mainline Thumb-2 with the DSP extension,
  the single-precision FPU, IT blocks, exclusive monitors shared between cores, and the full
  exception model (NVIC, priorities, BASEPRI, fault escalation, lazy FP stacking done eagerly). Like
  the chip's, the exclusive monitor covers the main SRAM alone: a store-exclusive anywhere else,
  PSRAM in the XIP window included, is made and still reports failure, so a loop that retries
  until it succeeds never ends (datasheet section 2.1.6.2). With
  no debugger a breakpoint is a HardFault, so the SDK's `panic`, which ends in one and whose default
  HardFault handler is another, locks the core up as it does on the chip; the log then names the
  cause and gives the core's registers. Each instruction is charged an approximate cycle count, and flash fetches go through a model of the 16
  KB XIP cache, so code runs at about the speed it does on the chip. Runs of straight-line code are
  decoded once into blocks of small handlers (`emu/block.inc`) and reused while the code they came
  from is unchanged, and on x86-64 hosts each block is then translated to native code
  (`emu/jit.inc`). Both behave exactly as stepping one instruction at a time:
  `PICOCALC_SIM_NO_JIT=1` keeps to the block handlers and `PICOCALC_SIM_NO_BLOCKS=1` steps.
  Breakpoints keep both in use: a block ends before any instruction with a breakpoint, and control
  never runs straight into one, so it comes back to check there first. The RP2040's Cortex-M0+
  cores run the ARMv6-M subset the same way, faulting on what the M0+ lacks (unaligned accesses,
  Thumb-2 instructions other than BL, MSR, MRS and the barriers).
- **Security extension.** Each Cortex-M33 has Secure and Non-secure states, with their banked
  stack pointers, masks, CONTROL, SysTicks and system control registers (Secure code reaches the
  Non-secure ones through the alias at `0xe002e000`), the SAU and the RP2350's IDAU, secure
  gateways (SG), BXNS and BLXNS, the TT instructions, SecureFaults, and exceptions that cross from
  one state to the other, which stack and clear the Secure registers before a Non-secure handler
  runs. Non-secure code is always stepped one instruction at a time, as each access it makes is
  checked against the SAU and IDAU; Secure code keeps the blocks and native code.
- **Protection.** With `--protection`, or "Enforce stack limits, privilege and the MPU" in
  Settings, the Cortex-M33's stack limits, privilege and MPUs are enforced as the processor
  enforces them, in both security states. Without it they are kept as set and read back, but not
  enforced, and the log says so once when firmware outside the boot ROM drops privilege or enables
  an MPU. An instruction that would leave the stack
  pointer below MSPLIM or PSPLIM is a UsageFault with STKOF and leaves it where it was, and so is
  an exception whose frame does not fit, which leaves it at the limit; CCR.STKOFHFNMIGN lifts the
  limits while the priority is HardFault's or higher. As on the processor, MSR to MSP or PSP and a
  new limit are not judged (only MSR to SP_NS is), and once a stack pointer is below its limit the
  next instruction to write it faults if it leaves it there. Unprivileged code reads the special
  registers as zero apart from the flags and CONTROL, its MSR and CPS change only the flags, its
  accesses to the system control space are BusFaults, and it can use a coprocessor only if CPACR
  grants it in full. An enabled MPU checks every load, store and instruction fetch with the
  privilege of the code (LDRT and STRT as unprivileged code's) by AP, XN, PRIVDEFENA and HFNMIENA,
  an address in two regions or in none having no access: a MemManage fault with DACCVIOL and the
  address in MMFAR, or IACCVIOL. An exception's frame is written and read with the privilege of the
  code it belongs to, by the MPU of the state whose stack it is on, so a frame that may not be is
  MSTKERR or MUNSTKERR, and one where there is no memory a BusFault with STKERR or UNSTKERR; the
  exception that was being taken stays pending behind that fault, or is taken first with the fault
  pending, whichever has the higher priority, and a return whose frame cannot be read goes to an
  exception that is waiting rather than fault, as the processor's tail-chaining does. Firmware
  that sets no limit, drops no privilege and enables no MPU runs as fast with `--protection` as
  without it. Blocks and native code go on being used wherever the running code may use a whole
  64 KB page in one way; a page that MPU regions cover only in part is checked access by access
  and code in it is stepped, as is all code while the stack pointer is below its limit. So
  firmware whose regions are smaller than that runs slower: Pimix's test of its processes takes
  nearly twice as long. `tests/protection` checks this.
- **ACCESSCTRL.** Its bus filters refuse, with a bus error, core and DMA accesses from a manager,
  security level or privilege an endpoint does not admit, at the datasheet's reset permissions (boot
  RAM is Secure only); its own registers want the password and a privileged writer, Non-secure code
  may pass on only what it was granted, and LOCK, CFGRESET and FORCE_CORE_NS work. GPIO_NSMASK
  decides what Non-secure code sees of the SIO GPIO registers and the IO bank and pads, including
  RP2350-E3 on an A2 in QFN-60; which GPIOs' interrupts go to IO_IRQ_BANK0_NS; and that Secure-only
  peripherals cannot be selected on Non-secure GPIOs. RESETS shows Non-secure code only its
  peripherals' resets, and DMA channels transfer at their SECCFG levels, which lock once a channel
  is programmed. `tests/trustzone` checks this and the security extension from both states.
- **Coprocessors.** The GPIO coprocessor is complete. The double-precision coprocessor (DCP), whose
  Secure and Non-secure instances are coprocessors 4 and 5, is modelled by what each canned
  operation computes rather than its internal datapath: operands are captured as doubles and the
  final read returns the IEEE result. The redundancy coprocessor (RCP, `emu/rcp.c`) follows the
  datasheet: salts, canaries, sequence counts, its checked assertions, pseudorandom delays, the NMI
  and stall an RCP fault brings on both cores, and the zeroed reads and ignored checks Non-secure
  code gets.
- **Boot ROM.** The RP2350 runs Raspberry Pi's ROM, built in. `emu/rom.c` holds a stand-in for it,
  which `--rp2350-rom stand-in` runs instead. The stand-in follows the real boot path (watchdog and
  reboot parameters, the picobin block loop, embedded and standalone partition tables, ATRANS
  address translation, load maps, BOOTSEL when nothing boots), runs core 1's launch handshake, and
  implements the ROM API the SDK and uf2loader call: flash operations, partition queries,
  `chain_image`, `reboot`, `get_sys_info` and so on. The RP2040 runs its real ROM, from a file the
  user supplies.
- **Peripherals.** Register-level models of what the PicoCalc firmware uses: SIO (FIFOs, spinlocks,
  doorbells and interpolators, in its Secure and Non-secure banks), IO bank and pads, TIMER0/1,
  watchdog, POWMAN's always-on timer, clocks/PLLs/tick generators, PL022 SPI, DesignWare I2C, PL011
  UART, PIO (all three blocks, stepped instruction by instruction on whole system clock cycles, so a
  fractional divider gives uneven ones as on the chip, except that the counting loop of
  pico-examples' PWM program, which PIO audio drivers use, skips ahead to its next edge, as does a
  jump to itself on X, Y or nothing, such as arduino-pico's cycle counter), 16-channel
  DMA, PWM, QMI direct mode with a W25Q flash (which programs a page when chip select goes high,
  and is busy for its datasheet's typical erase and program times) and an APS6404 PSRAM, TRNG, SHA-256 accelerator, OTP chip ID, boot RAM and boot locks. On
  the RP2040 the same models sit behind its register layout (`emu/rp2040.c`), with its own clock
  tree, resets, SIO hardware divider, RTC, and the SSI and XIP cache it reaches flash through; XIP
  reads get flash data only while the SSI and the flash's continuous-read mode are set up as boot2
  leaves them.
- **Timing.** Emulated time is paced against the host clock. Buses move data at the rate the
  firmware programmed (a 10 kHz I2C poll of the keyboard takes as long as it does on the board).
- **Pin timing.** A pin's change reaches the PIO's inputs a cycle plus the pads' delays later
  (6.2 to 6.8 ns there and back with the default 4 mA slow-slew pad on a PicoCalc, less at higher
  drive or fast slew), then through the 2-cycle input synchroniser unless it is bypassed, and a
  device answers an edge as late as the real part would. A PIO driver that samples too early or
  too late therefore reads the same wrong bits here as on the board.
- **Devices.** The LCD, SD card and keyboard controller answer whatever drives their pins: a
  PL022 or the I2C block, a PIO program, or bit-banging. A PIO program that shifts one bit out per clock (the
  common LCD driver) is recognised and run in bulk. The mainboard's ESP-PSRAM64H is modelled at its
  pins, SPI and QPI, answering 3.8 ns (rising) or 5.5 ns (falling) after the clock edge as a
  PicoCalc's did, and it logs a warning when firmware goes past the datasheet's clock limits
  (33 MHz for `0x03`, 133 MHz, 84 MHz across a 1 KB page) or holds CE# low beyond 8 µs. The
  LCD needs chip select high for at least 40 ns between transfers. A transfer that starts sooner is
  lost, with the data after it until the next command, and the first such gap is logged. That is
  what a PicoCalc did with a driver that left chip select high for about 27 ns between commands in
  cached code: almost nothing it drew appeared. The emulated time of a gap this short is an estimate,
  so `--lcd-warn-only` keeps the transfer and only logs the gap. The SD card refuses a block whose
  CRC is wrong once CMD59 has turned checking on, and logs it. It finishes writing a block almost at
  once, where a real card now and then takes far longer; `--card-busy` has it do so, and it then
  ignores everything sent until it is done.
- **Keyboard controller.** Every firmware sends a key that stays down again on the first scan
  (every 20 ms) after 300 ms and every 120 ms after that, as pressed for keys that type (letters,
  digits, Enter, Tab, Del, Backspace and the arrows) and as held for the rest, modifiers included;
  clockworkpi's sends its second one on the very next scan. `--kbd-firmware` chooses what the
  registers do, as each firmware's source has it:

  | | 1.2 | 1.4 | 1.6 and 1.7 | jcs's rewrite |
  | --- | --- | --- | --- | --- |
  | version (`0x01`) | 0 | 0 | `0x16` | `0x09`, and `0xCA` in `0x00` |
  | screen light (`0x05`) | 0 to 255 | 0 to 255 | 16 to 240 in steps of 16 | a step 0 to 9, or 10 to 255; reads as the step |
  | keyboard light (`0x0A`) | under 20 is off | under 20 is off | steps of 32, under 32 off | a step 0 to 3, or 4 to 255; reads as the step |
  | power-off (`0x0E`) | none, reads 0 | after N seconds, at least 6; reads 1 | as 1.4 | bit 7 or 6 and N seconds in bits 5-0 |
  | reset (`0x08`) | none | after N seconds, or a second after a read | as 1.4 | bit 7 or 6, after the delay in `0x02` bits 3-2 |

  The screen starts fully lit, where clockworkpi's firmware starts it at 32. Not modelled: 1.6's
  restart of its I2C after 2.5 s without a transfer, jcs's clock registers (`0x13` to `0x17`) and
  saved settings, and 1.1, which froze the bus on a read sent before any write and turned the
  screen dark when its light was read.
- **WiFi.** The SDK drives the CYW43439 over a half-duplex SPI from a PIO program, which is
  recognised and exchanges bits with the chip model directly. The model implements the gSPI bus
  registers and the backplane the radio firmware is downloaded into (the firmware in the UF2 is
  stored but never run), then serves the SDPCM channels that firmware would: ioctls and iovars on
  the control channel, scan, join and link events, and Ethernet frames, with the bus credits that
  pace the host. Frames go to `sim/net`, which answers ARP, DHCP, DNS and ping itself, relays UDP
  through a host socket per firmware port, and terminates TCP at a copy of lwIP running as the
  far end of every connection, each relayed over a host socket.
- **USB.** `emu/usb.c` is the controller as a full-speed device. Its write-one-to-clear bits clear
  through the atomic aliases as well, and it reads the endpoint and buffer control words in DPRAM
  and writes them back as each transaction completes, with double buffering, interrupts per buffer
  or per two, stalls, NAKs, aborts, and suspend after 3 ms without bus activity. `emu/usbhost.c` is
  the host on the cable. Each of its transactions happens at once but is followed by the time its
  packets would take at 12 Mb/s, and one the device NAKs is retried sooner or later depending on how
  long the device has had nothing. On a CDC ACM port it keeps a bulk IN transfer waiting, as Linux's
  cdc_acm does, and sends from a 4 KB buffer that `frontend/serial.c` fills from the terminal or
  the window's `frontend/terminal.c`, a VT100 emulator the window draws cell by cell. `emu/usbmsc.c`
  is its mass storage driver: SCSI commands over the bulk-only transport, with the stalls, halt
  clearing and data toggles that transport has, a FAT reader for mounting, and 64 KB writes for a
  copy. `emu/usbip.c` is the USB/IP server: its sockets are polled from an event, as the WiFi's are,
  so it too runs on the emulation thread, with a queue of URBs for each endpoint.
- **Sound.** `emu/pinwave.c` records the waveform of the audio pins without touching the chip: a
  PWM output as its slice settings, so a fast carrier costs nothing per cycle, and any other
  driver as edges stamped with the time the core or PIO state machine made them. It integrates
  that into the fraction of each 1/192000 s the pin was high. `sim/devices/audio.c` puts that
  through the board's filters, worked out from its resistors and capacitors, and resamples it to
  48 kHz. A PWM carrier above 20 kHz is taken as its average, since it is inaudible.

## Building

You need CMake 3.16+ and a C and C++ compiler. Nothing from the Pico SDK or an ARM toolchain is
needed.

```sh
cmake -S . -B build
cmake --build build -j
```

If SDL3 is not installed the build downloads SDL 3.4.18 (hash-pinned) and links it statically. On
Linux that needs the X11 and Wayland development headers, plus the audio ones for sound; the
packages are listed in `ci/build-linux.sh`, and SDL's configure step names any X11 one that is
missing. Installing the system package (`libsdl3-dev`, `brew install sdl3`) skips the download;
`-DPICOCALC_SIM_SDL=OFF` builds a headless-only binary. The window's menus are drawn with Dear ImGui
1.92.9b, downloaded (hash-pinned) with SDL unless `IMGUI_DIR` specifies a copy; its C++ runtime is
linked in, so the binary still needs only the C library. 

The build produces `build/picocalc-sim`, the emulator, and `build/tools/mkcard/picocalc-sim-mkcard`,
which makes SD card images.

### Windows

The Windows build is cross-compiled from Linux with MinGW-w64 (`apt install mingw-w64` on Debian
and Ubuntu):

```sh
cmake -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake
cmake --build build-win -j
```

That gives `build-win/picocalc-sim.exe`, `build-win/picocalc-sim-console.exe` and
`build-win/tools/mkcard/picocalc-sim-mkcard.exe`. Each is a single file that needs only DLLs Windows
ships with, so it can be copied to any 64-bit Windows 10 or 11 machine. MSYS2's MinGW-w64 should
build it natively on Windows the same way, but that is untested.

### Checking a change to the emulator

`PICOCALC_SIM_STOP_AT_MS=MS` stops a run at exactly that much emulated time, and with `--trace` the
exit report ends with a digest of both cores' registers, cycle time and instruction counts and all
of SRAM. Unthrottled headless runs are deterministic, so a change that should not alter behaviour
(such as a faster CPU path) must leave every digest as it was, and the three ways the CPU can run
(native code, `PICOCALC_SIM_NO_JIT=1` and `PICOCALC_SIM_NO_BLOCKS=1`) must give the same one:

```sh
PICOCALC_SIM_STOP_AT_MS=3000 build/picocalc-sim --headless --unthrottled --trace --flash none --no-card fw.uf2 2>&1 | grep digest
```

Powered off, or in the stand-in ROM's BOOTSEL, nothing runs, so the clock moves on to the stop time
without emulating anything: at once when unthrottled, at device speed otherwise. While GDB has the
machine halted the clock stays still and the run goes on. `ci/bootsel-stop-test.sh` starts the
Pico 2 with erased flash on Raspberry Pi's ROM and the stand-in, at both speeds, and checks that
each run stops at exactly the time given.

`PICOCALC_SIM_RESTART_AT_MS=MS` restarts the machine once at that emulated time, as the script
command `restart` does, and the run then starts again from power-on. Nothing of the first run may
survive it, so with `PICOCALC_SIM_STOP_AT_MS` the second run's digest must match a fresh launch's
(`ci/restart-test.sh` checks this for each firmware).

Instructions that the firmware runs rarely can escape both checks, so `tests/jit` runs a loop of
them often enough to be compiled and checks its result in all three ways (`ci/jit-test.sh`). It
covers REV, REV16, REVSH and CLZ, whose 32-bit encodings the JIT once compiled wrongly; an
instruction found to misbehave belongs there too.

`tests/arduino` checks two things arduino-pico firmware relies on (`ci/arduino-test.sh`): I2C to the
keyboard controller bit-banged on its pins, as arduino-pico's probe of an address is, and the PIO
cycle counter it runs under FreeRTOS, which picocalc-sim skips ahead instead of stepping, counted
against the timer. The `--trace` report says how many PIO instructions each block stepped one at a
time, and the check fails if the counter's loops were among them.

`tests/flash` erases, programs and reprograms 64 KB of flash through the boot ROM's routines, as the
SDK, UF2 Loader and PicoShell do, and checks what reads back (`ci/flash-test.sh`). Code decoded from
the ROM must survive that: the `--trace` report counts the blocks of code decoded, and the check
fails if writing flash made the emulator decode the ROM's routines again, which once slowed loading
a UF2 to a quarter of the device's speed.

`tests/resets` resets a UART and an SPI block while each has an event queued, with a character or
frames still going out, and checks that a timer alarm queued after it still fires
(`ci/reset-test.sh`). Resetting a UART, SPI, I2C, DMA or PIO block that way once cut the chip's list
of events short, and the emulator crashed.

`ci/flash-again-test.sh` starts `tests/resets`, has a script flash a copy of `tests/uart` cut short,
which must be refused, and then the whole file, which must replace it.

`tests/elf` starts, prints whether it is in flash or RAM, and locks up inside `stop_here`.
`ci/elf-test.sh` runs its ELF files, built for flash and for RAM, and checks that each starts, that
the lockup is reported inside `stop_here`, and that the flash one reaches the same state as its UF2.
It then checks that the UF2 takes its names from the ELF file beside it but not from another
build's, that a UF2 alone takes them from `--symbols` and from a script's `debug symbols`, which a
restart keeps, and that a breakpoint on `stop_here` moves to where new names put it.

`ci/partition-test.sh` writes a stand-in for uf2loader's first stage, whose partition table is in a
second block beyond the first 4 KB of flash as uf2loader's is, then writes tests/elf's app over it
as a UF2 and as an ELF file. It checks that the app lands in the app partition, that the loader is
left as it was, and that the app boots from the partition on Raspberry Pi's ROM and the stand-in. It
then checks that the app's code is taken for the app's image, but not for the loader's when the
loader is written again over it.

`tests/gdb` counts in a loop until a debugger sets `release`, then prints it and stops at a BKPT.
`ci/gdb-test.sh` runs it on the Pico 2 and the Pico with the GDB server on, and `ci/gdb-client.py`
debugs it over the protocol as GDB would: halting on attach and on request, a breakpoint and a step,
memory and registers through each core, the BKPT, programming flash, a reset that halts in the boot
ROM, and the names, a breakpoint with a condition, the calls, a profile and the history that
`monitor` takes.
`ci/debugger-test.sh` runs it under a script's `debug` commands instead, as the Debugger window
would: watching, halting, running on after a halt asked for while halted, a breakpoint and a step,
breakpoints that translated code must stop at (inside a block, at a return address and at an
interrupt handler), the BKPT halting and, once detached, raising a HardFault, and memory reads that
leave a UART's FIFO and the SIO's FIFO as they were. `ci/stops-test.sh` checks the
[stop commands](#breakpoints-and-stops) on the same program: data watches by variable and by
address, a fault stop, breakpoints with a condition, a logged message, `after`, `once`, `core` and
`disabled`, expressions, `print` in each format, the errors for mistyped ones, and every kind of
stop set again as it was when the names are loaded again. Given an FTP server UF2 for a WiFi board
as well, it checks SD card stops and a network connect stop.

`tests/calls` makes calls that nest, recurse, take a large stack frame or one sized at run time,
save r8-r11, return through r12 and go through the C library's hand-written `strcmp`, and that run
in an interrupt and on core 1, then faults. `ci/calls-test.sh` runs it on the Pico 2 and the Pico
and checks that Step over a call that recurses stops after it in the same frame, and that a
breakpoint on `isr_hardfault`, which the ELF file gives no size, stops there by that name. It checks
that the calls are found from the call frame information, from prologues alone with that information
hidden or damaged so that its entries lead out of the section, and from the stack alone with the UF2
and no ELF file; that Step out stops in each caller, also when deeper calls return to the same
instruction first, from an epilogue the call frame information leaves out, from a function that
returns through r12 after it has popped what it pushed, and from the stack alone partway through a
function after a call it made has returned; that the calls run on through a frame pointer, an
interrupt and the fault to `main`; and that core 1's calls end at the boot ROM code that started it,
also when they are found from its stack alone. It then steps one instruction at a time through
`main`'s calls, the interrupt, core 1's function and the fault, and has `ci/calls-steps.py` check
that each step changes the calls only as a call, a return or an exception would and that none is
guessed at, which goes through the linker's veneers and, on the Pico, the instructions that restore
r8-r11; and again with the call frame information hidden, where only the caller of the function with
an array sized at run time may be guessed at.

`tests/profile` spends known shares of its time in a few functions: one spins three times as long as
another, one calls itself five times before it spins, a loop's load takes two clock cycles to the
one of the add after it, one does little but call another that only returns, a timer interrupt
takes a twentieth of each millisecond, core 0 sleeps for a while each round, and core 1 spins in a
function whose caller ends with the call. `ci/profile-test.sh` runs it on the Pico 2 and the Pico
and checks that with the profiler sampling every 7 us, with and without callers, the machine ends up
exactly as it does without it, by comparing a dump of the whole machine; has `ci/profile-check.py`
check each of those shares in a profile taken with callers, that the function that calls itself
counts its time once, that the handler's time is not counted for `main`, that the time asleep is
counted at the WFE core 0 sleeps at, that samples at a call or a return have the callers they had
when the instruction started, and that a call that ends its function still has that function as
the caller; and checks that sampling goes on through a restart, and that a UF2 with no ELF file is
profiled by address and gets its names when the ELF file is loaded afterwards.

`tests/guards` takes the stack pointer below the lowest address of its stack in each way firmware
can: an interrupt's saved registers, each kind of instruction that lowers the stack pointer (four
on the Pico, eleven on the Pico 2), a function with a frame larger than the stack and calls that go too
deep on each core; and it reads and writes through a null pointer, after reading the boot ROM's
header and a ROM address past the first 4 KB as firmware may. `ci/guards-test.sh` runs it on the
Pico 2 and the Pico and checks that with both stops logging the machine ends up exactly as it does
without them, by comparing a dump of the whole machine; that each overflow is reported once, at its
instruction and with how far below it went, and the null pointer accesses with their addresses and
values; that a call that stays inside the stack, a push that ends at its lowest address, a push far
below it and a push by a thread on the process stack are not reported, nor the reads of the ROM;
that an instruction stepped into an overflow is reported; that a stop set to halt stops its core at
the instruction, with the calls that led there; that a UF2 with no ELF file needs the stack's lowest
address and is then reported the same; that the stops go on after a restart; and what the commands
refuse.

`tests/history` runs three loops written in assembly a known number of turns each, one of them
inside another and one that calls a function each turn, and two loops that only what they count
tells apart; then takes an SVC, three SysTick interrupts, starts and resets core 1, and ends in a HardFault.
`ci/history-test.sh` runs it on the Pico 2 and the Pico and checks that with history on the
machine ends up exactly as it does without it, by comparing a dump of the whole machine; that the
instructions listed for a stretch of code are those the core is at when it is stepped through the
stretch one instruction at a time, and the same again when it runs through it; that 5,000 steps in
a row are all listed; that a whole run gives the same history from translated code, from the block
interpreter and from single instructions, and the same instructions in the same order when repeats
are not counted; that each loop is listed once with its number of turns, the inner loop with its
own, and each instruction ran as often as the firmware makes it; that the exceptions are noted
where they were taken and returned from, and core 1's reset where it happened; that a listing that
starts inside a loop says so; that what ran while history was off is left out and marked; that the
history goes on through a restart, which is marked; that a UF2 with no ELF file is listed without
names; and what the commands refuse.

`ci/cardimg-test.sh` runs `picocalc-sim-cardimg-test`, which makes an image from a folder with the
code `picocalc-sim-mkcard` and the SD card files window share, then lists, copies out, adds, renames
and deletes files on it, and checks each result.

`emu/disasm.c` disassembles Thumb code for the Cortex-M33 and the Cortex-M0+, writing each
instruction as GNU objdump does. `ci/disasm-test.sh` runs `picocalc-sim-disasm-dump` over a
thousand spot checks in `tests/disasm/cases.txt`, then over every 16-bit encoding, 200,000
pseudo-random 32-bit ones, IT blocks and the RP2350 boot ROMs, and compares the output with digests
in `tests/disasm/digests.txt`. After changing the disassembler, run
`tests/disasm/objdump-check.py OBJDUMP build/picocalc-sim-disasm-dump --update` with an objdump that
knows Arm (`binutils-multiarch` or `arm-none-eabi-objdump`). It compares each of those sets with
objdump's text, allowing only for instructions the two cores lack, and rewrites both files when
nothing differs.

`tests/battery` prints the battery level the keyboard controller reports once a second, and
`ci/battery-test.sh` checks that it holds still by default, runs down and charges at the rate
`--battery-life` sets, stops at empty, and carries on from where it was across a restart.

`tests/lcd` draws the panel's power-on noise, then red, a white square, the square moved and blue,
100 ms apart. `ci/gif-test.sh` records it with `--gif`, unthrottled and at the PicoCalc's own pace,
and `ci/gif-check.py` decodes each file with a decoder of its own and checks that the pictures come
in that order, 100 ms apart, and fill the run; the two files must also be the same byte for byte.

`tests/protection` is a RAM image with a small kernel of its own that runs code on the process
stack, privileged or not, and records each fault: its registers, the stacked return address and
both stack pointers. It checks that each kind of instruction that lowers the stack pointer faults
at the limit, with the stack pointer and the memory below the limit as they were, and not when it
ends exactly at the limit; calls that run out of stack; MSR to PSP and to PSPLIM, which fault only
at the next instruction that leaves the stack pointer below; exception frames that cross PSPLIM and
MSPLIM, with SVCall left pending and taken after the fault, or first when UsageFault has the lower
priority; CCR.STKOFHFNMIGN; what unprivileged code reads and cannot write with MRS, MSR and CPS;
its accesses to the system control space, also with BusFault disabled, and to the ITM, which are
not faults; CPACR; the MPU on loads, stores and fetches by privileged and unprivileged code in
regions of each kind, in whole pages of one region and outside every region, with and without
PRIVDEFENA and HFNMIENA; vectors read whatever the MPU says of them; LDRT and STRT;
frames the MPU forbids and frames where there is no memory, on entry and on return; the
Non-secure stack limits, MSR to SP_NS and MSP_NS, SP_NS from unprivileged code, BLXNS with no
room for what it pushes, and the
Non-secure MPU; and exclusive loads and stores in the main SRAM and at a peripheral.
`ci/protection-test.sh` runs it as native code, as blocks and stepped, and wants the same digest
from all three. `tests/protection/build.sh` rebuilds it with `arm-none-eabi-gcc` alone.

`tests/uart` first fills UART1's transmit FIFO with the transmit interrupt masked, unmasks it, and
checks that the interrupt comes when the FIFO has drained to its trigger level, also when the level
is changed after that, while the firmware does nothing but wait. It then checks that input sent to
UART0 and UART1 by `tests/uart/uart.pcs` arrives a character
time apart at 115200 and 9600 baud (`ci/uart-test.sh`). `ci/uart-tcp-test.sh` sends the same input
from `ci/uart-tcp-client.py` through the UARTs' TCP servers, answering each line the firmware sends
only once the line has left the pin, and checks that a second client is turned away and that a
client can connect again after one leaves.

### Measuring the hardware

`tools/psramprobe` is firmware for a real PicoCalc, built on its own with the Pico SDK (the first
line of its `CMakeLists.txt` says how). Started from uf2loader, it measures in PIO cycles how long
SCK and the mainboard PSRAM's output take to reach the PIO at 96 to 252 MHz, runs rp2040-psram's
read and write programs at several clocks and dividers, and writes the results to `PSPROBE.TXT` on
the card. The emulator's pin timing comes from one such report, and running the probe in the
emulator should give the same one.

## Status

Tested with UF2s built from my own PicoCalc projects (`pcsh`, `picocalc_lua`, `picocalc-z80` and
`ftpserver`), pelrun's uf2Loader, BlairLeduc's PicoCalc shell, MicroPython, and ClockworkPi's PicoMite build:

| Firmware | Pico 2 | Pico 2 W | Pimoroni Plus 2 W | Pico | Pico W |
| --- | --- | --- | --- | --- | --- |
| pcsh | shell, SD, Lua | WiFi scan and join, DHCP, DNS, NTP, HTTP, ping to the gateway | boots with an 8 MB PSRAM heap | shell, SD | boots |
| picocalc_lua | boots, SD mounted, `sound` notes, `psram` on the mainboard PSRAM | WiFi scan and join, `psram` | boots | boots, `psram` | boots |
| picocalc-z80 | boots to its menu | boots to its menu | boots, finds and benchmarks the PSRAM | boots to its menu | boots to its menu |
| ftpserver | (no Pico 2 build) | FTP through a forward: login, list, transfers | same | (no Pico build) | same as Pico 2 W |
| uf2loader 2.4.1 | menu, flashing and chaining apps | not tried | not tried | menu, flashing and booting apps | not tried |
| PicoCalc shell 1.2 | running apps by name, `menu`, `bootsel`, its patched loader | not tried | not tried | RP2350 only | RP2350 only |
| PicoMite 6.00.02RC23 | MMBasic prompt after its first-boot flash format (about 20 s), `PLAY TONE` | not tried | same, on the non-W Plus 2 | not tried | not tried |
| MicroPython 1.29 | REPL on the USB serial console (`RPI_PICO2` build) | not tried | not tried | REPL on the USB serial console (`RPI_PICO` build) | not tried |

Not emulated yet, or not faithfully:

- **WiFi** is a virtual network rather than a radio. Access point mode is not modelled,
  broadcasts and multicasts (mDNS, SSDP) stay inside, it is IPv4 only, and the chip's Bluetooth
  is absent. Script `wait`s are host time, so a much slower host (or a sanitizer build)
  can type ahead of the firmware.
- **Sound** is the line signal the headphone jack gets. The speaker amplifiers' 226 Hz input
  high-pass and the speakers themselves are left out, and the volume knob is `--volume`. The
  window's sound breaks up when the emulation can't keep up with real time.
- **Speed.** On a 2.9 GHz i7, firmware that keeps both cores busy (picocalc_lua, picocalc-z80)
  runs at 1.7 to 2 times real time, and a Lua loop at about 2.3 times. Hosts other than x86-64 use
  the block handlers, at about 80% of real time for the same firmware.
- **Mainboard PSRAM timing** was measured on my PicoCalc hardware, with the default 4 mA slow-slew pads and
  at 12 mA fast slew; other pad settings are interpolated, and quad mode is unmeasured. A read
  that lands within a fraction of a nanosecond of a change, which varies from read to read on the
  board, gives the same answer every time here.
- **USB** has the controller only in device mode (host mode keeps its registers but moves nothing),
  and the host on the cable drives only a CDC ACM serial port and a mass storage drive, the first of
  each: other interfaces are for a computer attached over USB/IP, and the drive is read only to
  mount it and written only to copy a UF2. USB/IP carries no isochronous transfers, and has been
  checked with Linux's own attach but not yet usbip-win2's. The stand-in emulated RP2350 ROM
  (`--rp2350-rom stand-in`) has no USB boot.
- **RP2040 boards** use the pin and PSRAM timing measured on my RP2350, not yet checked on an
  RP2040. A RAM image the ROM jumps to straight after reset finds XIP not yet set up, and its
  flash reads give zeros; what a real RP2040 returns there is unverified.
- **RISC-V** images for the RP2350 are not supported.
- **Data watches** see the cores' and DMA's loads and stores, but not instruction fetches, the USB
  controller's use of its own RAM, or flash programmed through the boot ROM. Network stops see TCP
  connections the firmware opens, not UDP.
- **GDB** has no semihosting. While GDB has the cores halted the
  whole machine stands still, where on the chip only the timers and the watchdog pause for a
  debugger and the other peripherals run on. A step never enters an interrupt handler: interrupts
  that become due wait until the cores run again.
- **Windows:** `picocalc-sim-mkcard.exe` and the SD card files window read and write host file names
  in the system code page, so files whose names are not plain ASCII may not copy.
- **Protection** differs from the processor in these ways. An instruction that would cross a stack
  limit stores nothing, where the processor makes the stores that are at or above the limit, and
  a load that writes the stack pointer back below its limit has loaded its registers. A frame's
  floating-point registers are written on entry rather than lazily, so one the MPU forbids is
  MSTKERR at entry, not MLSPERR later. An exception return goes straight to a waiting exception
  only when its frame cannot be returned to; otherwise the frame is popped and pushed again, which
  shows only in the time taken. With an MPU off, the default memory map's execute-never attribute
  (peripherals and the system space) is not enforced. CPACR is enforced for unprivileged code only: privileged code can use a coprocessor
  whose field is clear. LDRT and STRT pass ACCESSCTRL with the privilege the core has. STIR and
  CCR.USERSETMPEND are not implemented. The RP2040's MPU is not applied. The exclusive monitor
  still wants the store at the very address of the load, where the chip's reserves 16 bytes, and
  another core's ordinary store does not end a reservation.
- ACCESSCTRL does not filter instruction fetches, or Secure loads and stores that the cores make straight to
  SRAM, ROM or cached XIP; PIO blocks still see Secure-only GPIOs and each other, DMA channels still
  see Secure-only peripherals' DREQs, and the DMA's own MPU and the security of its registers and
  interrupts are not modelled. OTP reads as unprogrammed apart from the chip ID.
- The keyboard controller follows its firmware's source; what it does on a PicoCalc has been
  checked only for 1.6's version. Release codes are an assumption, marked in
  `sim/devices/southbridge.c`.

## Roadmap

1. The RP2040 boards' pin and PSRAM timing measured on a physical Pico board.
2. A macOS build.
3. Bridged networking so the firmware gets an address on the LAN.
4. Add the option to allow auto-repeat of keys held down.

## Licence

picocalc-sim is released under the [MIT licence](LICENSE). Raspberry Pi's RP2350 boot ROMs in
[roms/rp2350](roms/rp2350) keep their own BSD licence, and files taken from other projects keep the
notices at their tops.
