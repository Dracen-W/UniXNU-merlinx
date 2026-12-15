#!/usr/bin/env python3
"""Build the merlinx GOP legacy display + FocalTech FT8719 + IOHIDDevice archive.

Uses the original IOMobileFramebufferLegacy ABI (scripts/data/merlinx-legacy-display-abi.json)
and IOHIDDevice ABI (scripts/data/merlinx-hid-device-abi.json) extracted from the prelinked
iPadOS 17.7.11 kernel.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
FTS_DIR = ROOT / 'drivers/FocalTechTouch'
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
sys.path.insert(0, str(ROOT / 'scripts'))
from native_prelink import macho
from kernel_target import TRIPLE
from dw_config import load_resolved_config, cflags_for
DW_CFG = load_resolved_config(ROOT)


def run(command, **kwargs):
    return subprocess.check_output([str(x) for x in command], timeout=120, **kwargs)


def require(value, why):
    if not value:
        raise SystemExit(why)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def extract_vtable_and_undef(obj_path: Path, vtable_sym: str, slot_count: int):
    raw = obj_path.read_bytes()
    image = macho(raw)
    st = next(p for c, p, _ in image['commands'] if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
    symbols = []
    for i in range(count):
        ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
        symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
    vtable = next(va for name, va, _ in symbols if name == vtable_sym)
    relocations = {}
    for segment in image['segments']:
        for section in segment['sections']:
            if section['va'] <= vtable < section['va'] + section['size']:
                ro, rc = struct.unpack_from('<2I', raw, section['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                        relocations[section['va'] + offset] = symbols[bits & 0xffffff][0]
    compiled = [relocations.get(vtable + 16 + i * 8) for i in range(slot_count)]
    require(all(compiled), f'Exact owned {slot_count}-entry vtable for {vtable_sym}')
    return symbols, compiled


def generate_firmware_c(fw_bin: Path, out_c: Path):
    if not fw_bin.is_file():
        raise SystemExit(
            f'Missing proprietary FT8719 panel firmware: {fw_bin}\n'
            'Extract /vendor/firmware/focaltech_ts_fw_xinli.bin from your merlinx device '
            '(see drivers/FocalTechTouch/firmware/README.md) or set FTS_FIRMWARE_BIN.'
        )
    raw = fw_bin.read_bytes()
    lines = [
        '#include <stdint.h>',
        f'const uint32_t fts_board_firmware_size = {len(raw)}u;',
        'const uint8_t fts_board_firmware[] = {',
    ]
    for i in range(0, len(raw), 16):
        chunk = ', '.join(f'0x{b:02x}' for b in raw[i:i + 16])
        lines.append(f'    {chunk},')
    lines.append('};\n')
    out_c.write_text('\n'.join(lines))


abi = json.loads((ROOT / 'scripts/data/merlinx-legacy-display-abi.json').read_text())
pure = abi['pure']
methods = [int(value, 16) for value in abi['methods']]
legacy_vptr = int(abi['legacy_vptr'], 16)
require(len(methods) == 338, 'merlinx legacy ABI needs exactly 338 methods')

hid_abi = json.loads((ROOT / 'scripts/data/merlinx-hid-device-abi.json').read_text())
hid_methods = [int(value, 16) for value in hid_abi['methods']]
hid_vptr = int(hid_abi['hid_vptr'], 16)
require(len(hid_methods) == 207, 'merlinx HID ABI needs exactly 207 methods')

header = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the exact original class, not source-level access
// to its private fields. The actual original metadata supplies its full
// Framebuffer/Service/IOService ancestry. Only qualified base prototypes may
// be called from source; opaque entries are original dispatch targets only.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};
static constexpr unsigned kLegacyVsyncClients=4992;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2184;
#define NATIVE_LEGACY_LEAVES(LEAF) LEAF(211) LEAF(242) LEAF(243) LEAF(292) LEAF(293) LEAF(322) LEAF(329)
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x1660-sizeof(IOService)];
public:
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5208)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5212)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+4880,sizeof(request));return request;
 }
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+4872,8);memcpy(&head,self+4880,8);memcpy(&tail,self+4888,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2408,8);memcpy(&previous,bytes+2416,8);
  if(previous!=self+4880)return false;
  if(next) {
   const void *link=self+4880;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2416,&link,8);
  } else if(tail!=bytes+2408)return false;
  memcpy(self+4872,&request,8);
  if(next) {memcpy(self+4880,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+4880;memcpy(self+4880,&empty,8);memcpy(self+4888,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(168, 338):
    if i == 184:
        header += ' virtual bool isMainDisplay();\n'
    elif i == 188:
        header += ' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif i == 212:
        if DW_CFG.get('CONFIG_XNU_DW_DISPLAY_IOS16_SFI_ABI', True):
            header += ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *)=0;\n'
        else:
            header += ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n'
    elif i == 246:
        header += ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif i == 276:
        header += ' virtual void kickSwapQueue();\n'
    elif i == 282:
        header += ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif i == 281:
        header += ' virtual void completeCurrentSwap();\n'
    elif i == 321:
        header += ' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n'
    elif i == 274:
        header += ' virtual bool startHardware();\n'
    elif i == 336:
        header += ' virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n'
    elif i == 287:
        header += ' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += '''};
static_assert(sizeof(IOMobileFramebufferLegacy)==0x1660,"Actual original instance extent");

// Override pixel copy routines on merlinx so every pixel stored to the active MT6768 OVL0
// foreground layer (L3_ADDR) carries opaque Alpha = 0xFF (preventing OVL per-pixel alpha tinting),
// and bound per-frame diagnostic scans after the first 2 frames to eliminate CPU stalls.
extern "C" volatile uint32_t native_legacy_frame_count;
extern "C" int merlinx_is_double_buffered(void);
extern "C" volatile void *merlinx_get_active_scanout_va(volatile void *default_dst);
extern "C" void merlinx_clean_scanout_range(const volatile void *va, size_t bytes);
extern "C" void merlinx_present_scanout(void);

static inline int merlinx_fast_frame_scan(const void *source, uint64_t sourceBytes,
    uint64_t sourceStride, uint32_t width, uint32_t height, uint64_t out[5]) {
    if (native_legacy_frame_count < 2) {
        return native_legacy_frame_scan(source, sourceBytes, sourceStride, width, height, out);
    }
    out[0]=1; out[1]=0; out[2]=0; out[3]=width?width-1:0; out[4]=height?height-1:0;
    return 1;
}

static inline int merlinx_fast_frame_colors(const void *source, uint64_t sourceBytes,
    uint64_t sourceStride, uint32_t width, uint32_t height,
    uint32_t colors[4], uint64_t counts[4], uint64_t *other) {
    if (native_legacy_frame_count < 2) {
        return native_legacy_frame_colors(source, sourceBytes, sourceStride, width, height, colors, counts, other);
    }
    for (unsigned i=0;i<4;++i){colors[i]=0;counts[i]=0;}
    *other=0;
    return 1;
}

static inline int merlinx_opaque_copy_pixels(volatile void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width, uint32_t height) {
    if (!native_legacy_copy_layout(destination,destinationBytes,destinationStride,
        source,sourceBytes,sourceStride,width,height)) return 0;
    volatile void *activeDst = merlinx_get_active_scanout_va(destination);
    uintptr_t dst=(uintptr_t)activeDst, src=(uintptr_t)source;
    int wide=!(dst&7) && !(destinationStride&7);
    const uint64_t alphaMask = 0xFF000000FF000000ULL;
    for (uint32_t row=0;row<height;++row) {
        uint32_t *out=(uint32_t *)(dst+row*destinationStride);
        const unsigned char *in=(const unsigned char *)(src+row*sourceStride);
        uint32_t column=0;
        if (wide) {
            uint64_t *out64=(uint64_t *)out;
            for (;column+16<=width;column+=16) {
                const unsigned char *p = in + (uint64_t)column * 4;
                __builtin_prefetch(p + 256, 0, 0);
                uint64_t v0,v1,v2,v3,v4,v5,v6,v7;
                __builtin_memcpy(&v0,p+0,8);  __builtin_memcpy(&v1,p+8,8);
                __builtin_memcpy(&v2,p+16,8); __builtin_memcpy(&v3,p+24,8);
                __builtin_memcpy(&v4,p+32,8); __builtin_memcpy(&v5,p+40,8);
                __builtin_memcpy(&v6,p+48,8); __builtin_memcpy(&v7,p+56,8);
                uint64_t *d64 = out64 + (column >> 1);
                d64[0]=v0|alphaMask; d64[1]=v1|alphaMask;
                d64[2]=v2|alphaMask; d64[3]=v3|alphaMask;
                d64[4]=v4|alphaMask; d64[5]=v5|alphaMask;
                d64[6]=v6|alphaMask; d64[7]=v7|alphaMask;
            }
        }
        for (;column<width;++column) {
            uint32_t value;
            __builtin_memcpy(&value,in+(uint64_t)column*4,4);
            out[column]=value | 0xFF000000U;
        }
    }
    merlinx_clean_scanout_range(activeDst, (size_t)height * (size_t)destinationStride);
    merlinx_present_scanout();
    return 1;
}

static inline uint64_t merlinx_opaque_copy_diff(volatile void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width, uint32_t height,
    void *shadow, int valid) {
    if (!native_legacy_copy_layout(destination,destinationBytes,destinationStride,
        source,sourceBytes,sourceStride,width,height)) return UINT64_MAX;
    if (merlinx_is_double_buffered()) {
        if (!merlinx_opaque_copy_pixels(destination, destinationBytes, destinationStride,
                source, sourceBytes, sourceStride, width, height)) {
            return UINT64_MAX;
        }
        return (uint64_t)height * (uint64_t)width * 4ULL;
    }
    volatile void *activeDst = merlinx_get_active_scanout_va(destination);
    uintptr_t dst=(uintptr_t)activeDst, src=(uintptr_t)source;
    if (!shadow || ((uintptr_t)shadow&7) || (dst&7) || (destinationStride&7) || (width&1)) return UINT64_MAX;
    if (native_legacy_frame_count <= 2) valid = 0;
    uint64_t stored=0;
    uint32_t firstDirtyRow = height;
    uint32_t lastDirtyRow = 0;
    const uint32_t words=width/2;
    const uint64_t alphaMask = 0xFF000000FF000000ULL;
    for (uint32_t row=0;row<height;++row) {
        uint64_t *out=(uint64_t *)(dst+row*destinationStride);
        const unsigned char *in=(const unsigned char *)(src+row*sourceStride);
        uint64_t *old=(uint64_t *)((unsigned char *)shadow+(uint64_t)row*width*4);
        uint32_t w=0;
        uint64_t rowStored=0;
        for (;w+8<=words;w+=8) {
            const unsigned char *p = in + (uint64_t)w * 8;
            __builtin_prefetch(p + 256, 0, 0);
            uint64_t v0,v1,v2,v3,v4,v5,v6,v7;
            __builtin_memcpy(&v0,p+0,8);  __builtin_memcpy(&v1,p+8,8);
            __builtin_memcpy(&v2,p+16,8); __builtin_memcpy(&v3,p+24,8);
            __builtin_memcpy(&v4,p+32,8); __builtin_memcpy(&v5,p+40,8);
            __builtin_memcpy(&v6,p+48,8); __builtin_memcpy(&v7,p+56,8);
            v0|=alphaMask; v1|=alphaMask; v2|=alphaMask; v3|=alphaMask;
            v4|=alphaMask; v5|=alphaMask; v6|=alphaMask; v7|=alphaMask;
            if (valid && !((v0^old[w])|(v1^old[w+1])|(v2^old[w+2])|(v3^old[w+3])|
                           (v4^old[w+4])|(v5^old[w+5])|(v6^old[w+6])|(v7^old[w+7]))) continue;
            uint64_t *d = out + w;
            d[0]=v0; d[1]=v1; d[2]=v2; d[3]=v3;
            d[4]=v4; d[5]=v5; d[6]=v6; d[7]=v7;
            uint64_t *s = old + w;
            s[0]=v0; s[1]=v1; s[2]=v2; s[3]=v3;
            s[4]=v4; s[5]=v5; s[6]=v6; s[7]=v7;
            rowStored+=64;
        }
        for (;w<words;++w) {
            uint64_t v;
            __builtin_memcpy(&v,in+(uint64_t)w*8,8);
            v |= alphaMask;
            if (valid && v==old[w]) continue;
            out[w]=v; old[w]=v; rowStored+=8;
        }
        if (rowStored) {
            if (row < firstDirtyRow) firstDirtyRow = row;
            lastDirtyRow = row;
            stored += rowStored;
        }
    }
    if (stored) {
        const volatile uint8_t *dirtyStart =
            (const volatile uint8_t *)activeDst + (size_t)firstDirtyRow * (size_t)destinationStride;
        const size_t dirtyBytes =
            (size_t)(lastDirtyRow - firstDirtyRow + 1u) * (size_t)destinationStride;
        merlinx_clean_scanout_range(dirtyStart, dirtyBytes);
    }
    return stored;
}

#define native_legacy_frame_scan   merlinx_fast_frame_scan
#define native_legacy_frame_colors merlinx_fast_frame_colors
#define native_legacy_copy_pixels  merlinx_opaque_copy_pixels
#define native_legacy_copy_diff    merlinx_opaque_copy_diff
'''
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

hid_header = '''// Generated from the qualified original image; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0-sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 bool setProperty(const OSSymbol *,OSObject *) override;
 bool willTerminate(IOService *,IOOptionBits) override;
 IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;
 IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 IOReturn message(UInt32,IOService *,void *) override;
 IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
'''
for i in range(168, 207):
    if i == 171:
        hid_header += ' virtual OSString *newTransportString() const;\n'
    elif i == 173:
        hid_header += ' virtual OSString *newProductString() const;\n'
    elif i == 180:
        hid_header += ' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const=0;\n'
    elif i == 181:
        hid_header += ' virtual IOReturn handleReport(IOMemoryDescriptor *,unsigned,IOOptionBits);\n'
    else:
        hid_header += f' virtual __attribute__((deprecated("Unqualified prototype: never call from source"))) void opaque{i}();\n'
hid_header += '};\nstatic_assert(sizeof(IOHIDDevice)==0xd0,"Original device instance size");\n'
(OUT / 'OriginalHidDeviceABI.h').write_text(hid_header)

fw_c = OUT / 'fts_firmware_blob.c'
fw_bin = Path(os.environ['FTS_FIRMWARE_BIN']) if os.environ.get('FTS_FIRMWARE_BIN') else FTS_DIR / 'firmware/focaltech_ts_fw_xinli.bin'
generate_firmware_c(fw_bin, fw_c)

run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'])
run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'])

record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))


def compile_cxx_with_xnu_record(src_path: Path, dst_obj: Path, extra_flags=None):
    args = record['arguments']
    command = []
    index = 0
    while index < len(args):
        value = args[index]
        if value == record['file']:
            command.append(str(src_path))
        elif value == '-o':
            command += ['-o', str(dst_obj)]
            index += 1
        elif value in ('-MF', '-MJ'):
            index += 1
        elif value == '-Xclang' and args[index + 1].startswith('-W'):
            index += 1
        elif not value.startswith('-W'):
            command.append(value)
        index += 1
    command += [
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
        '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
        '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(OUT),
        '-I', str(FTS_DIR),
    ]
    if extra_flags:
        command += extra_flags
    run(command, cwd=record['directory'])


soc_env = os.environ.get('UNIXNU_SOC', '').strip()
SOC_DIR = Path(soc_env) if soc_env else (ROOT / 'soc/mt6768')
SOC_INC = SOC_DIR / 'include'
SOC_AFE_C = SOC_DIR / 'audio/mt6768_afe.c'
SOC_I2C_C = SOC_DIR / 'i2c/mt6768_i2c.c'
require(SOC_AFE_C.is_file(), f'Missing {SOC_AFE_C}; ensure UniXNU-MT6768-common is updated')
require(SOC_I2C_C.is_file(), f'Missing {SOC_I2C_C}; ensure UniXNU-MT6768-common is updated')

hid_obj = OUT / 'MerlinxHidInput.o'
compile_cxx_with_xnu_record(ROOT / 'package/MerlinxHidInput.cpp', hid_obj)
compile_cxx_with_xnu_record(ROOT / 'package/MerlinxButtons.cpp', OUT / 'MerlinxButtons.o')
compile_cxx_with_xnu_record(ROOT / 'package/MerlinxAudio.cpp', OUT / 'MerlinxAudio.o', extra_flags=['-I', str(SOC_INC)])
compile_cxx_with_xnu_record(ROOT / 'package/MerlinxBacklight.cpp', OUT / 'MerlinxBacklight.o', extra_flags=['-I', str(SOC_INC)])
compile_cxx_with_xnu_record(ROOT / 'package/MerlinxBattery.cpp', OUT / 'MerlinxBattery.o', extra_flags=['-I', str(SOC_INC)])
compile_cxx_with_xnu_record(ROOT / 'package/MerlinxLegacyDisplay.cpp', OUT / 'MerlinxLegacyDisplay.o', extra_flags=cflags_for('DISPLAY', DW_CFG))
compile_cxx_with_xnu_record(FTS_DIR / 'FtsProbe.cpp', OUT / 'FtsProbe.o', extra_flags=cflags_for('FOCALTECH', DW_CFG))

obj = OUT / 'NativeLegacyDisplay.o'
symbols, compiled = extract_vtable_and_undef(obj, '__ZTV19NativeLegacyDisplay', 338)
hid_symbols, hid_compiled = extract_vtable_and_undef(hid_obj, '__ZTV14NativeHidInput', 207)

bindings = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': 0xfffffff004c0bbbc,
    '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff004c0bc08,
    '__ZN25IOMobileFramebufferLegacy10gMetaClassE': 0xfffffff006a45540,
    '__ZTV25IOMobileFramebufferLegacy': legacy_vptr - 16,
    '_native_legacy_surface_descriptor': 0xfffffff004a4e71c,
    '_native_legacy_surface_width': 0xfffffff004a4e7f4,
    '_native_legacy_surface_height': 0xfffffff004a4e7fc,
    '_native_legacy_surface_stride': 0xfffffff004a4e80c,
    '_native_legacy_surface_allocation': 0xfffffff004a4e834,
    '_native_legacy_surface_format': 0xfffffff004a4e7e4,
    '_native_legacy_surface_planes': 0xfffffff004a4e82c,
    '_native_legacy_vsync_notify_original': 0xfffffff004c1b838,
    '_native_legacy_set_refresh_properties': 0xfffffff004c23610,
    '__ZN11IOHIDDeviceC2EPK11OSMetaClass': int(hid_abi['c2'], 16),
    '__ZN11IOHIDDeviceD2Ev': int(hid_abi['d2'], 16),
    '__ZN11IOHIDDevice10gMetaClassE': int(hid_abi['gmeta'], 16),
    '__ZTV11IOHIDDevice': hid_vptr - 16,
}
for i, name in enumerate(compiled):
    if name and (name.startswith('__ZN25IOMobileFramebufferLegacy') or
                 name.startswith('__ZNK25IOMobileFramebufferLegacy')):
        bindings[name] = methods[i]

hid_owned = []
for i, name in enumerate(hid_compiled):
    if name and (name.startswith('__ZN14NativeHidInput') or name.startswith('__ZNK14NativeHidInput')):
        hid_owned.append(i)
    elif name and '11IOHIDDevice' in name:
        bindings[name] = hid_methods[i]
require(hid_owned == [0, 1, 7, 14, 86, 87, 111, 171, 173, 180], f'Unexpected NativeHidInput owned slots: {hid_owned}')

undefined = {n for n, _, kind in symbols if kind == 1 and 'IOMobileFramebufferLegacy' in n}
missing = undefined - set(bindings)
require(not missing, 'Unbound original Legacy symbols: ' + ', '.join(sorted(missing)))

hid_undefined = {n for n, _, kind in hid_symbols if kind == 1 and '11IOHIDDevice' in n}
hid_missing = hid_undefined - set(bindings)
require(not hid_missing, 'Unbound original IOHIDDevice symbols: ' + ', '.join(sorted(hid_missing)))

asm = OUT / 'original-bindings.S'
asm.write_text(''.join(f'.globl {name}\n.set {name}, {value:#x}\n' for name, value in sorted(bindings.items())))
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-Werror',
     '-c', asm, '-o', OUT / 'original-bindings.o'])

c_common = [
    'xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk,
    '-std=c99', '-O2', '-fno-builtin', '-fno-common', '-mkernel',
    '-Wall', '-Wextra', '-Werror', '-I', str(FTS_DIR), *cflags_for('FOCALTECH', DW_CFG),
]
run([*c_common, '-c', FTS_DIR / 'FtsProtocol.c', '-o', OUT / 'FtsProtocol.o'])
run([*c_common, '-c', FTS_DIR / 'FtsTouchCore.c', '-o', OUT / 'FtsTouchCore.o'])
run([*c_common, '-c', FTS_DIR / 'FtsHid.c', '-o', OUT / 'FtsHid.o'])
run([*c_common, '-c', fw_c, '-o', OUT / 'fts_firmware_blob.o'])
run([
    'xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk,
    '-std=c11', '-mgeneral-regs-only', '-O2', '-fno-builtin', '-fno-common', '-mkernel',
    '-Wall', '-Wextra', '-Werror', '-I', str(SOC_INC),
    '-c', SOC_AFE_C, '-o', OUT / 'mt6768_afe.o',
])
run([
    'xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk,
    '-std=c11', '-mgeneral-regs-only', '-O2', '-fno-builtin', '-fno-common', '-mkernel',
    '-Wall', '-Wextra', '-Werror', '-I', str(SOC_INC),
    '-c', SOC_I2C_C, '-o', OUT / 'mt6768_i2c.o',
])

llvm = Path('/opt/homebrew/opt/llvm/bin')
if not (llvm / 'llvm-objcopy').is_file():
    llvm = Path(shutil.which('llvm-objcopy')).parent
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])
hid_late = OUT / 'MerlinxHidInput.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_MerlinxHidInput.cpp', hid_obj, hid_late])
gop_obj = ROOT / 'build/native-gop-presenter/NativeGOPPresenter.o'
gop_late = OUT / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp', gop_obj, gop_late])
batt_late = OUT / 'MerlinxBattery.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_MerlinxBattery.cpp', OUT / 'MerlinxBattery.o', batt_late])

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run([
    'xcrun', 'ar', 'rcs', archive,
    late,
    hid_late,
    OUT / 'original-bindings.o',
    OUT / 'MerlinxButtons.o',
    OUT / 'MerlinxAudio.o',
    OUT / 'mt6768_afe.o',
    OUT / 'MerlinxBacklight.o',
    batt_late,
    OUT / 'mt6768_i2c.o',
    OUT / 'MerlinxLegacyDisplay.o',
    OUT / 'FtsProbe.o',
    OUT / 'FtsProtocol.o',
    OUT / 'FtsTouchCore.o',
    OUT / 'FtsHid.o',
    OUT / 'fts_firmware_blob.o',
    gop_late,
])
sources = [
    ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
    ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
    ROOT / 'drivers/FocalTechTouch/FtsProtocol.c',
    ROOT / 'drivers/FocalTechTouch/FtsTouchCore.c',
    ROOT / 'drivers/FocalTechTouch/FtsHid.c',
    ROOT / 'drivers/FocalTechTouch/FtsProbe.cpp',
    ROOT / 'package/MerlinxButtons.h',
    ROOT / 'package/MerlinxButtons.cpp',
    ROOT / 'package/MerlinxAudio.h',
    ROOT / 'package/MerlinxAudio.cpp',
    ROOT / 'package/MerlinxBacklight.h',
    ROOT / 'package/MerlinxBacklight.cpp',
    ROOT / 'package/MerlinxBattery.h',
    ROOT / 'package/MerlinxBattery.cpp',
    ROOT / 'package/MerlinxHidInput.cpp',
    ROOT / 'package/MerlinxLegacyDisplay.cpp',
    ROOT / 'scripts/data/merlinx-legacy-display-abi.json',
    ROOT / 'scripts/data/merlinx-hid-device-abi.json',
    ROOT / 'scripts/build-gop-legacy-display.py',
]
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources if p.exists()},
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    generated_hid_abi_sha256=sha(OUT / 'OriginalHidDeviceABI.h'),
    compiled_object_sha256=sha(obj),
    late_object_sha256=sha(late),
    hid_late_object_sha256=sha(hid_late),
    archive_sha256=sha(archive),
    virtual_entries=358,
    hid_virtual_entries=207,
    owned_entries=[i for i, name in enumerate(compiled) if name and 'NativeLegacyDisplay' in name],
    hid_owned_entries=hid_owned,
    original_instructions_modified=False,
    display_presented=False,
    hardware_tested=False), indent=2) + '\n')
print(f'PASS: merlinx GOP legacy display + FT8719 HID archive ({len(bindings)} original bindings)')
