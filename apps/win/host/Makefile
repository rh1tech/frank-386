# Host build of the native Windows core for snapshot tests (gcc, Linux).
# -m32: LPARAM/LONG carry pointers, as on the 32-bit target.
CC      ?= gcc
M32     ?= -m32
CFLAGS  ?= $(M32) -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined
ifdef XRIP      # (xrip.sh)
CC       = arm-linux-gnueabihf-gcc
M32      = -DXRIP_CORE -marm -march=armv7ve+fp -static -no-pie -fno-pie -U__arm__ -Wl,-z,noexecstack
ifdef TRACES
M32     += -DXRIP_TRACES
endif
CFLAGS   = $(M32) -O1 -g -Wall -Wextra -Wno-unused-parameter
endif
INC      = -I../include -I../core -I../ddi -I../user -I.
CORE     = $(wildcard ../core/*.c)
USER     = $(wildcard ../user/*.c)
HOST     = host_drivers.c
# GDI test: no USER, so no tasks, files and export tables
GDICORE  = $(filter-out ../core/exports.c ../core/task.c ../core/file.c ../core/logo.c \
            ../core/ne.c ../core/ne_boot.c ../core/ne_exec.c \
            ../core/ne_guest.c ../core/ne_guest_api.c ../core/ne_guest_dos.c ../core/ne_guest_user.c ../core/ne_guest_more.c \
            ../core/ne_res.c ../core/ne_guest_int21.c ../core/ne_guest_call.c ../core/ne_guest_kernel.c \
            ../core/x86bridge.c ../core/windll.c ../core/sound.c ../core/trace.c \
            ../core/pe.c ../core/pe_api.c ../core/pe_user.c ../core/pe_dlls.c ../core/pe_nls.c \
            ../core/pe_w32.c \
            ../core/winreg.c,$(CORE))

# the applications, built in; each WinMain gets its own name
APPS     = demo.o progman.o pmgroup.o $(P98) pmgroup98.o notepad.o clock.o calc.o control.o winfile.o taskman.o winmine.o winhelp.o hlpfile.o \
           winweb.o winweb-page.o winweb-style.o winweb-layout.o winweb-script.o winweb-picture.o winweb-svg.o winweb-text.o winweb-cache.o \
           winweb-pool.o winweb-prelude.o host_net.o host_js.o net-html.o net-inflate.o \
           appinfo.o
# the native DLLs, built in (host_dlls.c names them); each WinDllInit its own
DLLS     = lzexpand.o ver.o ddeml.o mmsystem.o wave.o midi.o mci.o mci_wave.o mci_avi.o snd.o sounds.o audio.o video.o vfw.o volume.o mixer.o commdlg.o olecli.o olesvr.o sound.o system.o mouse.o epson9.o host_dlls.c host_midi.c host_wave.c

all: test_gdi test_x86bridge test_ne test_ne_image test_ne_guest test_ne_guest_api test_ne_boot test_ne_multi test_ne_launch test_ne_rm_gate test_ne_run NEFIXTURES winhost winhost800 winhostvga HOSTWIN

test_gdi: $(GDICORE) $(HOST) test_gdi.c
	$(CC) $(CFLAGS) $(INC) -o $@ $^

# The bridge has no pointer-sized Win16 types, so it also runs on a 64-bit host.
test_x86bridge: ../core/x86bridge.c test_x86bridge.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ $^

# Self-contained NE parser and staged relocation regression tests.
test_ne: ../core/ne.c test_ne.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ $^

test_ne_image: ../core/ne.c test_ne_image.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ $^

test_ne_guest: ../core/ne.c ../core/ne_guest.c test_ne_guest.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ $^

test_ne_guest_api: ../core/ne_guest_api.c test_ne_guest_api.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined $(INC) -o $@ $^

# NE programs for WINN on the target (each with a DOS MZ stub): ordinal
# imports, MessageBox, a counted loop, an invalid instruction, a hang; two
# built by Open Watcom.
NEAPP-fixture.exe: mkne_winexec.py
	python3 mkne_winexec.py $@
NEDIALOG.EXE: mkne_dialog.py
	python3 mkne_dialog.py $@
NELOOP-fixture.exe: mkne_loop.py
	python3 mkne_loop.py $@
NEFAULT.EXE: mkne_fault.py
	python3 mkne_fault.py $@
NEHANG.EXE: mkne_fault.py
	python3 mkne_fault.py --hang $@
NESTACK.EXE: mkne_fault.py
	python3 mkne_fault.py --stack $@
NECLI.EXE: mkne_fault.py
	python3 mkne_fault.py --cli $@
NEOUT.EXE: mkne_fault.py
	python3 mkne_fault.py --out $@
NECR0.EXE: mkne_fault.py
	python3 mkne_fault.py --cr0 $@
NEHLT.EXE: mkne_fault.py
	python3 mkne_fault.py --hlt $@
NEFPU.EXE: mkne_fpu.py
	python3 mkne_fpu.py $@
NEUNDEF.EXE: mkne_undef.py
	python3 mkne_undef.py $@
NEINST.EXE: mkne_installer.py
	python3 mkne_installer.py $@

WINNTEST.FON: mkfon.py ../core/sysfont.c ../core/gdi_text.c
	python3 mkfon.py $@
WINNTEST.HLP: mkhlp.py
	python3 mkhlp.py $@
WINNTEST.TTF: mkttf.py ../core/sysfont.c ../core/gdi_text.c
	python3 mkttf.py WINNTEST.TTF WINNTEST.FOT
WINNTEST.FOT: WINNTEST.TTF
OWHELLO.EXE OWBUSY.EXE OWLOAD.EXE OWSETUP.EXE OWWIN.EXE OWMENU.EXE OWSEGS.EXE OWDEMO.EXE OWFILE.EXE OWFILEL.EXE OWRES.EXE OWKERN.EXE OWUSE.EXE \
	OWDLL.DLL OWDLL2.DLL OWFPU.EXE OWAPI.EXE OWGDI.EXE OWAPI2.EXE OWMETA.EXE OWSYS.EXE OWSPEED.EXE OWFONT.EXE OWHELP.EXE OWDLG.EXE OWMISC.EXE OWSND.EXE OW31.EXE OWTT.EXE OWMORE.EXE OWDRV.DLL OWVFW.EXE OWVIDC.DRV OW95.EXE OW95X.EXE OWMIDI.EXE OWPRINT.EXE OWLAND.EXE OWMIXER.EXE OWWAVE.EXE OWHOOK.EXE OWDDE.EXE OWREAL.EXE OWCTL.EXE: mkne_watcom.py
	python3 mkne_watcom.py $(basename $@) $@
# Win32 programs (PE) built by Open Watcom
OW32.EXE OW32DLL.DLL OW32S.EXE OW32X.EXE OW32W.EXE OW32H.EXE OW32D.EXE OW32G.EXE OW32P.EXE OW32V.EXE OW32C.EXE: mkpe_watcom.py
	python3 mkpe_watcom.py $(basename $@) $@
TRAY32.EXE BAR32.EXE: mkpe_clang.py
	python3 mkpe_clang.py $(basename $@) $@
# a self-loading program (OWSEGS's segments after a loader of its own)
SELFLOAD.EXE: mkne_selfload.py OWSEGS.EXE
	python3 mkne_selfload.py OWSEGS.EXE $@
NEFIXTURES: NEAPP-fixture.exe NEDIALOG.EXE NELOOP-fixture.exe NEFAULT.EXE NEHANG.EXE \
	NESTACK.EXE NECLI.EXE NEOUT.EXE NECR0.EXE NEHLT.EXE NEFPU.EXE NEUNDEF.EXE NEINST.EXE OWHELLO.EXE OWBUSY.EXE OWLOAD.EXE OWSETUP.EXE \
	OWWIN.EXE OWMENU.EXE OWSEGS.EXE OWDEMO.EXE OWFILE.EXE OWFILEL.EXE OWRES.EXE OWKERN.EXE \
	OWUSE.EXE OWDLL.DLL OWDLL2.DLL OWFPU.EXE OWAPI.EXE OWGDI.EXE OWAPI2.EXE OWMETA.EXE OWSYS.EXE OWSPEED.EXE OWFONT.EXE OWHELP.EXE OWDLG.EXE OWMISC.EXE OWSND.EXE OW31.EXE OWTT.EXE OWMORE.EXE OWDRV.DLL OWVFW.EXE OWVIDC.DRV OW95.EXE OW95X.EXE OWMIDI.EXE OWPRINT.EXE OWLAND.EXE OWMIXER.EXE OWWAVE.EXE OWHOOK.EXE OWDDE.EXE OWREAL.EXE OWCTL.EXE WINNTEST.FON WINNTEST.HLP WINNTEST.TTF WINNTEST.FOT \
	OW32.EXE OW32DLL.DLL OW32S.EXE OW32X.EXE OW32W.EXE OW32H.EXE OW32D.EXE OW32G.EXE OW32P.EXE OW32V.EXE OW32C.EXE TRAY32.EXE BAR32.EXE SELFLOAD.EXE

test_ne_multi: ../core/ne.c ../core/ne_guest.c test_ne_multi.c NEAPP-fixture.exe
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ ../core/ne.c ../core/ne_guest.c test_ne_multi.c

test_ne_launch: ../core/ne.c test_ne_launch.c NELOOP-fixture.exe
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ ../core/ne.c test_ne_launch.c

# Host-compiled ARM executor with mocked shared DOS CPU and real API marshaller.
test_ne_rm_gate: ../core/ne_exec.c ../core/ne_guest_api.c test_ne_rm_gate.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -D__arm__ -ffunction-sections -fdata-sections \
		-Wl,--gc-sections -fsanitize=address,undefined -Igate_mock -o $@ \
		../core/ne_guest_api.c test_ne_rm_gate.c

# NE programs end to end on the emulator's own i386 core (its source as is,
# the Pico SDK and the rest of the firmware stood in for by x86run/).
X86RUN_CFLAGS = -m32 -O1 -g -w -Ui386 -DNO_PAGING -DI386_MODE -include x86run/pico.h -Ix86run -I../../../src
i386-host.o: ../../../src/i386.c x86run/pico.h
	$(CC) $(X86RUN_CFLAGS) -c -o $@ $<
# and its coprocessor (WIN87EM's programs); doubles aligned as on the ARM,
# whose offsets src/fpu_state.h has (struct FPU is fpu.c's own)
fpu-host.o: ../../../src/fpu.c x86run/pico.h
	$(CC) $(X86RUN_CFLAGS) -malign-double -c -o $@ $<

X86RUN   = x86run/i386_host.c x86run/ne_host.c i386-host.o fpu-host.o
# The same on XRIP with fast16 and fast32, what the firmware has: ARM code, so
# all of the test is, and runs under qemu-arm (xrip.sh).
ifdef XRIP
X86RUN       = x86run/ne_host.c xrip-host.o fast16_m33.o fast32_m33.o fast32p_m33.o xrip-fpu.o
XRIP_CFLAGS  = -g -O2 -mthumb -march=armv7ve+fp -mtune=cortex-m33 -fno-pie -fno-stack-protector -w -DNO_PAGING \
	-DFAST16=1 -DFAST32=1 -DFAST16_COUNT -I../../../tools/fast16_test/stub -I../../../src
ifdef TRACES    # (as tools/fast16_test/run.sh --jit32 with a large arena)
XRIP_CFLAGS += -DFAST16_JIT=1 -DXLAT=1 -DXLAT_HOST_TEST -DXLAT_ARENA_SIZE=524288u -DXLAT_SLICE_US=400u -DXLAT_TRACES=1 \
	-DXLAT_HLE=1 -DXLAT_SRAM_ARENA_SIZE=36864u -DJIT32_TEST_ARENA=24576u -DXRIP_TRACES -I../../../src/fdos/xlat
XLAT_SOURCES = $(wildcard ../../../src/fdos/xlat/*.c) ../../../src/xrip386/fast16_jit.c ../../../src/xrip386/fast32_jit.c
X86RUN      += $(patsubst %.c,xrip-%.o,$(notdir $(XLAT_SOURCES)))
xrip-%.o: ../../../src/fdos/xlat/%.c
	$(CC) $(XRIP_CFLAGS) -c -o $@ $<
xrip-%.o: ../../../src/xrip386/%.c
	$(CC) $(XRIP_CFLAGS) -c -o $@ $<
endif
xrip-host.o: x86run/xrip_host.c $(wildcard ../../../src/xrip386/*)
	$(CC) $(XRIP_CFLAGS) -Ix86run -c -o $@ $<
fast32p_m33.o: ../../../src/xrip386/fast32_m33.S
%_m33.o: ../../../src/xrip386/%_m33.S
	$(CC) $(XRIP_CFLAGS) -c -o $@ $<
xrip-fpu.o: ../../../src/fpu.c
	$(CC) $(XRIP_CFLAGS) -c -o $@ $<
endif
test_ne_run: test_ne_run.c $(X86RUN) ../core/ne_exec.c ../core/ne_guest.c ../core/ne.c \
		../core/ne_boot.c ../core/ne_guest_api.c ../core/x86bridge.c
	$(CC) -std=c11 $(M32) -O1 -g -Wall -Wextra -Werror -DWINN_NE_HOST -DWINN_NE_EXEC_NO_PE -Ix86run -o $@ test_ne_run.c \
		$(X86RUN) ../core/ne_exec.c ../core/ne_guest.c ../core/ne.c ../core/ne_boot.c \
		../core/ne_guest_api.c ../core/x86bridge.c -lm

# Real/Protected/Real machine-code emitter checks (64-bit host compatible).
test_ne_boot: ../core/ne_boot.c test_ne_boot.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o $@ $^

# Host cursor regression is 64-bit safe and does not need native GDI.
all check: test_cursor_wait test_sbwave
test_cursor_wait: ../core/cursor.c test_cursor_wait.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined $(INC) -o $@ $^
# SBWAVE.DLL on a model of the emulator's SB16 and DMA
test_sbwave: test_sbwave.c ../../windll/sbwave/sbwave.c ../include/wave_driver.h
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined $(INC) -I../../api \
		-DWinDllInit=sbwave_WinDllInit -o $@ test_sbwave.c ../../windll/sbwave/sbwave.c

# The tests that take a file
check: test_x86bridge test_ne test_ne_image test_ne_guest test_ne_guest_api test_ne_boot test_ne_multi test_ne_launch test_ne_rm_gate test_ne_run test_media NEFIXTURES
	./test_x86bridge && ./test_ne && ./test_ne_image && ./test_ne_guest && ./test_ne_guest_api && \
	./test_ne_boot && ./test_ne_multi NEAPP-fixture.exe && ./test_ne_launch NELOOP-fixture.exe && \
	./test_ne_rm_gate && ./test_ne_run NEDIALOG.EXE NELOOP-fixture.exe NEFAULT.EXE NEHANG.EXE \
		NESTACK.EXE NECLI.EXE NEOUT.EXE NECR0.EXE NEHLT.EXE NEFPU.EXE NEUNDEF.EXE OWHELLO.EXE OWBUSY.EXE \
		OWSEGS.EXE
	./test_cursor_wait
	./test_sbwave
	./test_media

test_media: test_media.c ../../windll/mmsystem/audio.c ../../windll/mmsystem/video.c ../../windll/mmsystem/sounds.c ../../windll/mmsystem/audio.h ../../windll/mmsystem/video.h
	$(CC) $(CFLAGS) $(INC) -o $@ $(filter %.c,$^)

demo.o: ../../winapps/demo/demo.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=demo_WinMain -c -o $@ $<

progman.o: ../../winapps/progman/progman.c ../../winapps/progman/pmgroup.h
	$(CC) $(CFLAGS) $(INC) -DWinMain=progman_WinMain -c -o $@ $<
pmgroup.o: ../../winapps/progman/pmgroup.c ../../winapps/progman/pmgroup.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
# PROG98 has the groups too: its own copy of them, by other names here
PM_NAMES = groups ngroups init load save make_main group_named add_group delete_group items_changed \
	remove_item item_icon forget_icon program_path numbers edit_item edit_group ask_run run run_in run_startup \
	dde_start dde_stop dde_message
PM98     = $(foreach n,$(PM_NAMES),-Dpm_$(n)=pm98_$(n))
P98      = prog98.o p98bar.o p98menu.o p98fold.o p98file.o p98link.o
$(P98): %.o: ../../winapps/prog98/%.c ../../winapps/prog98/prog98.h ../../winapps/progman/pmgroup.h
	$(CC) $(CFLAGS) $(INC) $(PM98) -DWinMain=prog98_WinMain -c -o $@ $<
pmgroup98.o: ../../winapps/progman/pmgroup.c ../../winapps/progman/pmgroup.h
	$(CC) $(CFLAGS) $(INC) $(PM98) -c -o $@ $<

notepad.o: ../../winapps/notepad/notepad.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=notepad_WinMain -c -o $@ $<

clock.o: ../../winapps/clock/clock.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=clock_WinMain -c -o $@ $<

calc.o: ../../winapps/calc/calc.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=calc_WinMain -c -o $@ $<

control.o: ../../winapps/control/control.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=control_WinMain -c -o $@ $<

winfile.o: ../../winapps/winfile/winfile.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=winfile_WinMain -c -o $@ $<

taskman.o: ../../winapps/taskman/taskman.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=taskman_WinMain -c -o $@ $<

winmine.o: ../../winapps/winmine/winmine.c
	$(CC) $(CFLAGS) $(INC) -DWinMain=winmine_WinMain -c -o $@ $<
winhelp.o: ../../winapps/winhelp/winhelp.c ../../winapps/winhelp/hlpfile.h
	$(CC) $(CFLAGS) $(INC) -DWinMain=winhelp_WinMain -c -o $@ $<
# WINWEB with the firmware's reader of tags, and files for the network
# and its JavaScript; the stack as in core/task.c
WINWEB_INC = $(INC) -I../../api -DDOS_NET_HOST_API=host_net_api -DDOS_JS_HOST_API=host_js_api \
             -DWINAPP_STACK=1048576 -DWinMain=winweb_WinMain
winweb.o: ../../winapps/winweb/winweb.c ../../winapps/winweb/winweb.h ../../api/dos_net.h
	$(CC) $(CFLAGS) $(WINWEB_INC) -c -o $@ $<
winweb-%.o: ../../winapps/winweb/%.c $(wildcard ../../winapps/winweb/*.h) ../../api/dos_net.h
	$(CC) $(CFLAGS) $(WINWEB_INC) -c -o $@ $<
winweb-prelude.o: ../../winapps/winweb/prelude.S ../../winapps/winweb/prelude.js
	$(CC) $(M32) $(if $(XRIP),-D__arm__) -I../../winapps/winweb -c -o $@ $<
# the engine without the sanitizers: it is not under test
host_js.o: host_js.c ../../../src/js_api.c $(wildcard ../../../src/quickjs/*) ../../api/dos_js.h ../../api/dos_js_list.h
	$(CC) $(M32) -O2 -g -w -c -o $@ $<
host_net.o: host_net.c ../../api/dos_net.h
	$(CC) $(CFLAGS) -c -o $@ $<
net-%.o: ../../../src/%.c ../../../src/%.h ../../api/dos_net.h
	$(CC) $(CFLAGS) -Inet_mock -c -o $@ $<
hlpfile.o: ../../winapps/winhelp/hlpfile.c ../../winapps/winhelp/hlpfile.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<

lzexpand.o: ../../windll/lzexpand/lzexpand.c
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=lzexpand_WinDllInit -c -o $@ $<
ver.o: ../../windll/ver/ver.c
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=ver_WinDllInit -c -o $@ $<
ddeml.o: ../../windll/ddeml/ddeml.c ../include/ddeml.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=ddeml_WinDllInit -c -o $@ $<
mmsystem.o: ../../windll/mmsystem/mmsystem.c ../include/mmsystem.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=mmsystem_WinDllInit -c -o $@ $<
wave.o: ../../windll/mmsystem/wave.c ../../windll/mmsystem/audio.h ../include/wave_driver.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
sounds.o: ../../windll/mmsystem/sounds.c
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
audio.o: ../../windll/mmsystem/audio.c ../../windll/mmsystem/audio.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
midi.o: ../../windll/mmsystem/midi.c ../include/midi_driver.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
mci.o: ../../windll/mmsystem/mci.c ../include/mmsystem.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
mci_wave.o: ../../windll/mmsystem/mci_wave.c ../../windll/mmsystem/audio.h ../include/wave_driver.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
mci_avi.o: ../../windll/mmsystem/mci_avi.c ../../windll/mmsystem/audio.h ../../windll/mmsystem/video.h ../../windll/mmsystem/vfw.h ../include/wave_driver.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
snd.o: ../../windll/mmsystem/snd.c ../../windll/mmsystem/audio.h ../include/wave_driver.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
video.o: ../../windll/mmsystem/video.c ../../windll/mmsystem/video.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
vfw.o: ../../windll/mmsystem/vfw.c ../../windll/mmsystem/vfw.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
volume.o: ../../windll/mmsystem/volume.c ../include/mmsystem.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
mixer.o: ../../windll/mmsystem/mixer.c ../include/mmsystem.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<
commdlg.o: ../../windll/commdlg/commdlg.c ../include/commdlg.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=commdlg_WinDllInit -c -o $@ $<
olecli.o: ../../windll/olecli/olecli.c ../../windll/ole_picture.h ../include/ole.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=olecli_WinDllInit -c -o $@ $<
olesvr.o: ../../windll/olesvr/olesvr.c ../../windll/ole_picture.h ../include/ole.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=olesvr_WinDllInit -c -o $@ $<
sound.o: ../../windll/sound/sound.c ../include/sound.h ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=sound_WinDllInit -c -o $@ $<
system.o: ../../windll/system/system.c ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=system_WinDllInit -c -o $@ $<
mouse.o: ../../windll/mouse/mouse.c ../ddi/windll.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=mouse_WinDllInit -c -o $@ $<

epson9.o: ../../windll/epson9/epson9.c ../ddi/windll.h ../include/printer_driver.h
	$(CC) $(CFLAGS) $(INC) -DWinDllInit=epson9_WinDllInit -c -o $@ $<

# their names and icons, from their CMakeLists.txt and .icon files
appinfo.c: mkappinfo.py $(wildcard ../../winapps/*/CMakeLists.txt) $(wildcard ../../winapps/*/*.icon)
	python3 mkappinfo.py ../../winapps > $@

appinfo.o: appinfo.c
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<

# with Win16 programs, on the emulator's i386 core (as test_ne_run)
winhost: $(CORE) $(USER) $(HOST) host_main.c $(APPS) $(DLLS) $(X86RUN)
	$(CC) $(CFLAGS) $(INC) -DWINN_NE_HOST -Ix86run -o $@ $^ -lm

# the VGA800 driver module, built in, with fake planar video memory
winhost800: $(CORE) $(USER) $(HOST) host_main.c $(APPS) ../../windrv/vga800/vga800.c
	$(CC) $(CFLAGS) $(INC) -I. -I../drivers/dos -DHOST_VGA800 -DWINDRV_HOST -o $@ $^ -lm

# winhost with the built-in VGA driver (640x480 in 16 colours, the target's
# default), fake planar video memory
winhostvga: $(CORE) $(USER) $(HOST) host_main.c $(APPS) $(DLLS) $(X86RUN) ../drivers/dos/disp_vga.c
	$(CC) $(CFLAGS) $(INC) -I. -I../drivers/dos -DHOST_VGA -DWINDRV_HOST -DWINN_NE_HOST -Ix86run -o $@ $^ -lm

# the Windows directory of the tests: stand-ins for the application files
# (the applications themselves are built in), a DOS program and a text file
HOSTWIN: NEFIXTURES
	mkdir -p HOSTWIN
	cp NEDIALOG.EXE NEFAULT.EXE NEHANG.EXE NEINST.EXE OWHELLO.EXE OWBUSY.EXE OWLOAD.EXE OWSETUP.EXE OWWIN.EXE OWMENU.EXE OWSEGS.EXE \
		OWDEMO.EXE OWFILE.EXE OWFILEL.EXE OWRES.EXE OWKERN.EXE OWUSE.EXE OWDLL.DLL OWDLL2.DLL OWFPU.EXE \
		OWAPI.EXE OWGDI.EXE OWAPI2.EXE OWMETA.EXE OWSYS.EXE OWSPEED.EXE OWFONT.EXE OWHELP.EXE OWDLG.EXE OWMISC.EXE OWSND.EXE OW31.EXE OWTT.EXE OWMORE.EXE OWDRV.DLL OWVFW.EXE OWVIDC.DRV OW95.EXE OW95X.EXE OWMIDI.EXE OWPRINT.EXE OWLAND.EXE OWMIXER.EXE OWWAVE.EXE OWHOOK.EXE OWDDE.EXE OWREAL.EXE OWCTL.EXE WINNTEST.FON WINNTEST.HLP WINNTEST.TTF WINNTEST.FOT \
		OW32.EXE OW32DLL.DLL OW32S.EXE OW32X.EXE OW32W.EXE OW32H.EXE OW32D.EXE OW32G.EXE OW32P.EXE OW32V.EXE OW32C.EXE TRAY32.EXE BAR32.EXE SELFLOAD.EXE HOSTWIN/
	cp ../../compiled/win31x/WIN.INI HOSTWIN/
	touch HOSTWIN/DEMO.EXE HOSTWIN/PROGMAN.EXE HOSTWIN/PROG98.EXE HOSTWIN/NOTEPAD.EXE HOSTWIN/CLOCK.EXE HOSTWIN/CALC.EXE HOSTWIN/CONTROL.EXE HOSTWIN/WINFILE.EXE HOSTWIN/TASKMAN.EXE HOSTWIN/WINMINE.EXE HOSTWIN/WINWEB.EXE HOSTWIN/WINN.EXE HOSTWIN/NC.EXE
	mkdir -p HOSTWIN/DOCS
	printf 'Notepad test file\n\tTabbed line\tand more\nThis is a rather long line that goes on and on past the right edge of the window so that horizontal scrolling is needed to see its end.\nLast line\n' > HOSTWIN/README.TXT
	python3 mkweb.py HOSTWIN/WEB/TEST
	mkdir -p HOSTWIN/DOCS/SUB
	cp HOSTWIN/README.TXT HOSTWIN/DOCS/README.TXT

clean:
	rm -rf test_gdi test_x86bridge test_ne test_ne_image test_ne_guest test_ne_guest_api test_ne_boot test_ne_multi test_ne_launch test_ne_rm_gate test_ne_run i386-host.o *-fixture.exe NEDIALOG.EXE NEFAULT.EXE NEHANG.EXE NESTACK.EXE NECLI.EXE NEOUT.EXE NECR0.EXE NEHLT.EXE NEFPU.EXE NEUNDEF.EXE NEINST.EXE OWHELLO.EXE OWBUSY.EXE OWLOAD.EXE OWSETUP.EXE OWWIN.EXE OWMENU.EXE OWSEGS.EXE OWDEMO.EXE OWDEMO.TMP OWFILE.EXE OWFILEL.EXE OWRES.EXE OWKERN.EXE OWUSE.EXE OWDLL.DLL OWDLL2.DLL OWFPU.EXE OWAPI.EXE OWGDI.EXE OWAPI2.EXE OWMETA.EXE OWSYS.EXE OWSPEED.EXE OWFONT.EXE OWHELP.EXE OWDLG.EXE OWMISC.EXE OWSND.EXE OW31.EXE OWTT.EXE OWMORE.EXE OWDRV.DLL OWVFW.EXE OWVIDC.DRV OW95.EXE OW95X.EXE OWMIDI.EXE OWPRINT.EXE OWLAND.EXE OWMIXER.EXE OWWAVE.EXE OWHOOK.EXE OWDDE.EXE OWREAL.EXE OWCTL.EXE OW32.EXE OW32DLL.DLL OW32S.EXE OW32X.EXE OW32W.EXE OW32H.EXE OW32D.EXE OW32G.EXE OW32P.EXE OW32V.EXE OW32C.EXE TRAY32.EXE BAR32.EXE SELFLOAD.EXE WINNTEST.FON WINNTEST.HLP WINNTEST.TTF WINNTEST.FOT winhost winhost800 winhostvga *.o *.ppm *.png appinfo.c HOSTWIN

.PHONY: all check clean HOSTWIN NEFIXTURES

clean: clean_cursor_wait
clean_cursor_wait:
	rm -f test_cursor_wait test_sbwave test_media
.PHONY: clean_cursor_wait
