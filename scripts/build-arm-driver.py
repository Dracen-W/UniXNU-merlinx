#!/usr/bin/env python3
"""Compile the generic platform expert against the actual source-kernel ABI."""
import argparse
import json
import tomllib
from pathlib import Path
import shutil
import subprocess
import sys

from kernel_target import ARCH, TRIPLE, check_object
from dw_config import load_resolved_config, cflags_for

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
catalog = {entry['id']: entry for entry in tomllib.loads((ROOT / 'components.toml').read_text())['component']
           if entry['kind'] == 'driver' and any(name.endswith('.cpp') for name in entry.get('source_files', []))}
aliases = {entry.get('legacy_name', identifier): identifier for identifier, entry in catalog.items()}
auxiliary = ['NativeLegacyDisplay', 'NativeGOPPresenter', 'NativeOfflineGPU', 'NativeOfflineAccelerator', 'NativeIOGPUProviderProbe']
parser.add_argument('component', choices=sorted(set(catalog) | set(aliases) | set(auxiliary)))
parser.add_argument('--negative-aes-kat', action='store_true', help='Isolated own-source wrong-answer refusal control; never changes original inputs')
parser.add_argument('--verified-root', action='store_true', help='Authenticate all actual disk reads against an independently signed immutable policy')
parser.add_argument('--verified-root-bundle', action='store_true', help='Select exactly one capacity-matching policy per device, then independently authenticate it')
parser.add_argument('--negative-verified-block', action='store_true', help='Negative own-buffer control: corrupt only the completed DMA snapshot')
args = parser.parse_args()
identifier = aliases.get(args.component, args.component)
if identifier == 'ShengUfs' and ARCH == 'arm64e':
    if any((args.negative_aes_kat, args.verified_root, args.verified_root_bundle, args.negative_verified_block)):
        parser.error('The source UFS runtime always uses the authenticated policy bundle of the OS profile')
    raise SystemExit(subprocess.call([sys.executable, ROOT / 'scripts/build-sheng-source-storage.py', '--tree', ROOT]))
metadata = catalog.get(identifier, {})
runtime = metadata.get('legacy_name', identifier)
args.component = runtime
if args.verified_root_bundle and not args.verified_root:
    parser.error('A policy bundle requires verified block mode')
if args.verified_root_bundle and args.negative_verified_block:
    parser.error('Select either bundle policy qualification or the isolated DMA snapshot fault')
if (args.verified_root or args.negative_verified_block) and args.component != 'NativeVirtioBlock':
    parser.error('Verified block mode requires the concrete read-only block transport')
if args.negative_verified_block and not args.verified_root:
    parser.error('The isolated input fault requires verified block mode')
component = args.component
recipe = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
record = json.loads(recipe.read_text().strip().rstrip(','))
directory = 'GopFramebuffer' if runtime in ('NativeLegacyDisplay', 'NativeGOPPresenter') else 'AdrenoMetal' if runtime in ('NativeOfflineGPU', 'NativeOfflineAccelerator', 'NativeIOGPUProviderProbe') else identifier
filename = next((name for name in metadata.get('source_files', []) if name.endswith('.cpp')), runtime + '.cpp')
source = ROOT / 'drivers' / directory / filename
outputs = metadata.get('outputs', [])
archive_output = next((path for path in outputs if path.endswith('.a')), None)
aux_dirs = {'NativeLegacyDisplay':'native-legacy-display', 'NativeGOPPresenter':'native-gop-presenter',
            'NativeOfflineGPU':'native-offline-gpu', 'NativeOfflineAccelerator':'native-offline-accelerator',
            'NativeIOGPUProviderProbe':'native-original-provider'}
out = ROOT / Path(archive_output or outputs[0]).parent if outputs else ROOT / 'build' / aux_dirs[runtime]
if args.verified_root:
    out = ROOT / ('build/virtio-mmio-block-verified-fault' if args.negative_verified_block else 'build/virtio-mmio-block-verified')
    if args.verified_root_bundle:
        out = ROOT / 'build/virtio-mmio-block-verified-bundle'
out.mkdir(parents=True, exist_ok=True)
if args.negative_aes_kat:
    if component != 'NativeAES':
        parser.error('The own-source KAT control requires NativeAES')
    out = ROOT / 'build/software-aes-kat-negative'
    out.mkdir(parents=True, exist_ok=True)
    text = source.read_text()
    marker = '0x76,0x49,0xab,0xac'
    if text.count(marker) != 1:
        raise SystemExit('The exact own-source NIST answer was not uniquely identified')
    (out / 'OriginalAESABI.h').write_bytes(source.with_name('OriginalAESABI.h').read_bytes())
    source = out / 'NativeAES.cpp'
    source.write_text(text.replace(marker, '0x77,0x49,0xab,0xac'))
dw_cfg = load_resolved_config(ROOT)
if component == 'NativeLegacyDisplay' and dw_cfg.get('CONFIG_XNU_DW_DISPLAY_IOS16_SFI_ABI', True):
    # Stage a build-time copy of NativeLegacyDisplay.cpp into build/native-legacy-display/
    # so the external drivers/GopFramebuffer submodule stays 100% clean.
    # iOS 16.7.16 (20H392) IOMobileFramebufferUserClient selector 74 calls slot 212
    # (supportedFrameInfo) with only 3 explicit arguments (index, count, key); x4 still
    # holds IOMobileFramebufferUserClient*. The upstream iPadOS 17 4-arg implementation
    # wrote *mask=0 (str wzr, [x4]), zeroing the low 32 bits of the client's vptr.
    text = source.read_text()
    old_sfi = (
        '    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {\n'
        '        if(!count || !key || !mask)return kIOReturnBadArgument;\n'
        '        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;\n'
        '    }'
    )
    new_sfi = (
        '    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key) override {\n'
        '        if(!count || !key)return kIOReturnBadArgument;\n'
        '        *count=0;bzero(key,64);return kIOReturnUnsupported;\n'
        '    }'
    )
    if old_sfi not in text:
        raise SystemExit('Expected 4-arg supportedFrameInfo not found in NativeLegacyDisplay.cpp')
    text = text.replace(old_sfi, new_sfi, 1)
    if dw_cfg.get('CONFIG_XNU_DW_DISPLAY_CPU_GPU_FENCE', True):
        # Wire NativeLegacyDisplay::gpuWrote() into the CPU-copy scanout path so
        # the CPU never copies an IOSurface while Mali-G52 is still rendering into it.
        old_start_call = '        startVsync();startDirect();return true;'
        new_start_call = (
            '        startVsync();startDirect();startCpuFenceSync();return true;\n'
            '    }\n'
            '    void startCpuFenceSync() {\n'
            '        if(fenceTimer || !primary)return;\n'
            '        if(!&native_adreno_fences && !&native_adreno_fences_detail && !&native_adreno_surface_fence)return;\n'
            '        IOWorkLoop *loop=getWorkLoop();\n'
            '        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;\n'
            '        if(!fenceTimer || loop->addEventSource(fenceTimer)!=kIOReturnSuccess) {\n'
            '            OSSafeReleaseNULL(fenceTimer);\n'
            '            return;\n'
            '        }\n'
            '        unsigned irqMode=1;PE_parse_boot_argn("gop-fence-irq",&irqMode,sizeof(irqMode));\n'
            '        gopFenceIrq=(irqMode!=0);\n'
            '        if(gopFenceIrq && &native_adreno_register_display_wake) {\n'
            '            fenceWakeSource=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::fenceWakeFired);\n'
            '            if(fenceWakeSource) {\n'
            '                if(loop->addEventSource(fenceWakeSource)==kIOReturnSuccess) {\n'
            '                    fenceWakeSource->enable();\n'
            '                    native_adreno_register_display_wake(&NativeLegacyDisplay::fenceWakeCallback,this);\n'
            '                } else {\n'
            '                    OSSafeReleaseNULL(fenceWakeSource);\n'
            '                }\n'
            '            }\n'
            '        }'
        )
        if old_start_call not in text:
            raise SystemExit('Expected startVsync();startDirect(); not found in NativeLegacyDisplay.cpp')
        text = text.replace(old_start_call, new_start_call, 1)

        old_cpu_map = '        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);'
        new_cpu_map = (
            '        if(fenceTimer && !gpuWrote(request)) {transferred=true;return;}\n'
            '        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);'
        )
        if old_cpu_map not in text:
            raise SystemExit('Expected CPU-copy source map not found in NativeLegacyDisplay.cpp')
        text = text.replace(old_cpu_map, new_cpu_map, 1)
    staged = out / 'NativeLegacyDisplay.cpp'
    staged.write_text(text)
    source = staged
if component == 'NativeRamBlock':
    # Stage a fresh build-time copy of drivers/RamBlock into build/ram-block/src/
    # and apply patches/ramblock/sparse-hash64.patch before compiling.
    # This keeps the upstream RamBlock submodule working tree 100% clean,
    # stays idempotent across repeated incremental builds, and replaces the
    # legacy NativeRamBlock.o binary-patch hack (which wrapped page indices at
    # 2 GiB / 19 bits and caused APFS block aliasing on 120 GiB scratch-data.img).
    ramblock_patch = ROOT / 'patches/ramblock/sparse-hash64.patch'
    if not ramblock_patch.is_file():
        raise SystemExit(f'Missing required RamBlock build-time patch: {ramblock_patch}')
    stage_dir = out / 'src'
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    stage_dir.mkdir(parents=True, exist_ok=True)
    for src_file in sorted(source.parent.iterdir()):
        if src_file.is_file() and src_file.suffix in ('.cpp', '.h'):
            shutil.copy2(src_file, stage_dir / src_file.name)
    # Use POSIX `patch` rather than `git apply` because build/ lives inside the
    # parent git repo; --batch --forward fails loudly if a future upstream sync
    # introduces a context conflict.
    subprocess.run(
        ['patch', '-d', str(stage_dir), '-p1', '--batch', '--forward', '-i', str(ramblock_patch)],
        check=True,
    )
    source = stage_dir / filename
destination = out / (component + '.o')
arguments = record['arguments']
command = []
index = 0
while index < len(arguments):
    value = arguments[index]
    if value == record['file']:
        command.append(str(source))
    elif value == '-o':
        command.extend(['-o', str(destination)])
        index += 1
    elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
        index += 1
    elif not value.startswith('-W'):
        command.append(value)
    index += 1
command.extend(['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                '-Wno-unnecessary-virtual-specifier', '-I', str(ROOT / '.cache/xnu-work/osfmk')])
if component in ('NativeVirtioBlock', 'NativeRamBlock', 'NativeUfs', 'NativeEmmc'):
    command += ['-I', str(ROOT / 'build/storage-abi/include')]
    if args.verified_root:
        command += ['-I', str(ROOT / 'kits/VerifiedRoot/include'), '-DNATIVE_VERIFIED_BLOCK=1']
    if args.negative_verified_block:
        command += ['-DNATIVE_VERIFIED_BLOCK_INJECT_FAULT=1']
    if args.verified_root_bundle:
        command += ['-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1']
if component == 'NativeUfs':
    command += ['-I', str(ROOT / 'kits/VerifiedRoot/include'), '-I', str(ROOT / 'drivers/VirtioMmioBlock'),
                '-DNATIVE_VERIFIED_BLOCK=1', '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1', '-mgeneral-regs-only']
if component == 'NativeEmmc':
    command += ['-mgeneral-regs-only', *cflags_for('NATIVEEMMC', dw_cfg)]
if component=='NativeOfflineGPU':
    command += ['-I',str(ROOT/'drivers/VirtioMmioConsole')]
if component in ('NativeLegacyDisplay','NativeHidInput'):
    command += ['-I', str(out), '-I', str(ROOT / 'drivers/GopFramebuffer')]
if component == 'NativeAdreno':
    command += ['-I', str(ROOT / 'kits/ArmSmmu4K'), '-I', str(ROOT / 'kits/AdrenoPM4'),
                '-I', str(ROOT / 'kits/sheng'), '-I', str(ROOT / 'kits/Sm8550Platform'), '-I', str(ROOT / 'kits/AdrenoFirmware'),
                '-I', str(ROOT / 'build/sheng-gmu'), '-I', str(ROOT / 'build/adreno740/include')]
(out / 'compile-command.json').write_text(json.dumps(command, indent=2) + '\n')
result = subprocess.run(command, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
(out / 'compile.log').write_text(result.stdout)
if result.returncode:
    raise SystemExit(result.stdout[-3500:])
check_object(destination.read_bytes(), component)
archive = out / ('lib' + identifier + '.a')
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, destination], check=True)
print(f'{identifier}: -Werror build and {TRIPLE} object audit passed')
