"""Inventory active runtime declarations and overlay reviewed semantic coverage."""
import argparse
import json
from pathlib import Path
import re
import tomllib


SDK = Path(__file__).resolve().parents[1]
UNKNOWN = 'undetermined'
MISSING = 'unimplemented'

# A fixed result can be the API contract or a simulation. Keep reviews explicit.
REVIEWS = {
    'kernel': {
        'functional': {
            'RtlUlongByteSwap': 'Reverses the four byte lanes of the input.',
            'RtlUshortByteSwap': 'Reverses the two byte lanes of the input.',
            'IoInvalidDeviceRequest': 'The default dispatch result is STATUS_INVALID_DEVICE_REQUEST.',
        },
        'partial': {
            'HalReturnToFirmware': 'Supports exit and relaunch for images known to the host.',
            'NtReadFile': 'Inline completion. Explicit async offsets preserve the file cursor.',
            'NtReadFileScatter': 'Uses the shared transfer path without all NT alignment checks.',
            'NtWriteFileGather': 'Uses the shared transfer path without all NT alignment checks.',
            'NtWriteFile': 'Uses host mounts and the runtime I/O completion implementation.',
            'FscGetCacheSize': 'Returns mutable configuration for a simulated cache with no cached pages.',
        },
        'stub': {
            'XcVerifyPKCS1Signature': 'Returns true without verifying the signature.',
            'XcModExp': 'Returns zero without computing modular exponentiation.',
            'RtlWalkFrameChain': 'Returns zero without collecting frames.',
            'KeSaveFloatingPointState': 'Reports success without saving state.',
            'KeRestoreFloatingPointState': 'Reports success without restoring state.',
            'MmQueryAddressProtect': 'Reports read/write for every address.',
            'MmSetAddressProtect': 'Leaves page permissions unchanged.',
            'KeConnectInterrupt': 'Reports success without installing a handler.',
            'KeDisconnectInterrupt': 'Reports success without removing a handler.',
            'KeIsExecutingDpc': 'Always reports false for the host scheduling model.',
            'PhyGetLinkState': 'Returns a fixed link state.',
            'HalIsResetOrShutdownPending': 'Always reports false.',
        },
    },
    'hle': {
        'functional': {
            'WSAGetLastError': 'Returns mutable thread-local socket error state.',
        },
        'partial': {
            'DirectSoundCreateBuffer': 'Creates a buffer in the host mixer with a subset of guest formats and effects.',
            'IDirectSoundBuffer_SetEG': 'Software amplitude, pitch and cutoff envelope approximation.',
            'IDirectSoundStream_SetEG': 'Software envelopes including release and stream completion.',
            'IDirectSoundBuffer_SetFilter': 'Approximates DLS2 low-pass, other modes bypass.',
            'CDirectSoundStream_SetFilter': 'Approximates DLS2 low-pass, other modes bypass.',
            'IDirectSoundBuffer_SetNotificationPositions': 'Mixer position and stop events at source frame granularity.',
            'IDirectSoundBuffer_StopEx': 'Supports envelope release; scheduled stop timing remains unimplemented.',
            'XInputSetState': 'Connected pad feedback completes inline. Physical motors depend on SDL and the device.',
            'XInputGetState': 'Supplies state through the runtime input device mapping.',
        },
        'stub': {
            'XNetGetEthernetLinkStatus': 'Always reports a link without inspecting a network adapter.',
            'D3DDevice_Release': 'Returns a fixed reference count.',
        },
    },
}

# These bodies have no side effects and omit the operation named by the export.
NO_OPS = {
    'kernel': '''
        KeEnterCriticalRegion KeLeaveCriticalRegion MmPersistContiguousMemory
        MmLockUnlockBufferPages MmLockUnlockPhysicalPage ObfDereferenceObject
        KeInitializeInterrupt KeSetDisableBoostThread HalRegisterShutdownNotification
        FscInvalidateIdleBlocks HalWriteSMCScratchRegister HalEnableSecureTrayEject
        IoDismountVolume IoDismountVolumeByName ObReferenceObjectByPointer ObfReferenceObject
        AvSetDisplayMode PhyInitialize IoStartPacket IoStartNextPacket IoMarkIrpMustComplete
        IofCompleteRequest XcDESKeyParity XcKeyTable
    ''',
    'hle': '''
        XOnlineStartup XOnlineCleanup XNetUnregisterKey IDirectSound_Release
        DirectSoundUseLightHRTF IDirectSound_SetEffectData IDirectSound_EnableHeadphones
        IDirectSound_SetMixBinHeadroom IDirectSound_CommitDeferredSettings
        IDirectSound_SetDopplerFactor IDirectSound_SetRolloffFactor IDirectSound_SetDistanceFactor
        IDirectSound_SetVelocity IDirectSound_SetI3DL2Listener IDirectSound_CommitEffectData
        D3D_BlockOnTime CDevice_KickOff D3DDevice_SetFlickerFilter
        D3DDevice_SetSoftDisplayFilter D3DDevice_EnableOverlay D3DDevice_FlushVertexCache
        D3DDevice_SetTile
    ''',
}
UNSUPPORTED = {'IoCreateDevice', 'IoBuildSynchronousFsdRequest', 'IoSynchronousFsdRequest', 'IofCallDriver'}


def inventory(sdk=SDK):
    runtime = sdk / 'runtime'
    kernel = {}
    hle = {}
    ordinal_source = runtime / 'kernel/ordinals.cpp'
    table = ordinal_source.read_text(encoding='utf-8').split('kNames[] = {', 1)[1].split('};', 1)[0]
    names = re.findall(r'"([^"]+)"|\bnullptr\b', table)

    def entry(domain, name, source=None, match=None):
        result = {'name': name, 'status': UNKNOWN if source else MISSING}
        if source:
            path, content = source
            result['source'] = str(path.relative_to(sdk)).replace('\\', '/')
            result['line'] = content.count('\n', 0, match.start()) + 1
            if fixed := re.match(r'\s*\{\s*return\s+([\w+\-]+)\s*;\s*\}', content[match.end():]):
                result['return_expression'] = fixed[1]
        for status, reviewed in REVIEWS[domain].items():
            if source and name in reviewed:
                result.update(status=status, notes=reviewed[name])
        if 'return_expression' in result:
            if name in NO_OPS[domain].split():
                result.update(status='stub', notes='Returns a fixed result without performing the named operation.')
            if domain == 'kernel' and name in UNSUPPORTED:
                result.update(status=MISSING, notes='The registered handler only returns failure or a null result.')
        return result

    for ordinal, name in enumerate(names):
        if name:
            kernel[ordinal] = dict(entry('kernel', name), ordinal=ordinal)
    for path in sorted((runtime / 'kernel').glob('*.cpp')):
        content = path.read_text(encoding='utf-8')
        for pattern in (r'^KERNEL_(?:EXPORT|FASTCALL|DATA)\((\d+),\s*(\w+)[^\n{]*?\)(?=\s*[;{])',
                        r'\bRegister(?:Export|Data)\((\d+),\s*"(\w+)"'):
            for match in re.finditer(pattern, content, re.MULTILINE):
                ordinal = int(match[1])
                declared = kernel.get(ordinal)
                if not declared or declared['name'] != match[2] or 'source' in declared:
                    raise ValueError(f'{path}: duplicate or inconsistent kernel ordinal {ordinal} ({match[2]})')
                kernel[ordinal] = dict(entry('kernel', match[2], (path, content), match), ordinal=ordinal)

    builds = {}
    ltcg_builds = {}
    sig_files = sorted(
        [*((sdk.parent / 'xdk').glob('*/signatures.toml')), *((sdk.parent / 'xdk').glob('*/ltcg_*.toml'))]
    )
    for path in sig_files:
        is_ltcg = path.name.startswith('ltcg_')
        for name, sig in tomllib.loads(path.read_text(encoding='utf-8')).get('symbols', {}).items():
            if isinstance(sig, dict) and sig.get('len') and sig.get('hash'):
                builds.setdefault(name, set()).add(path.parent.name)
                if is_ltcg:
                    ltcg_builds.setdefault(name, set()).add(path.parent.name)
            hle.setdefault(name, entry('hle', name))
    for path in sorted((runtime / 'xdk').glob('*.cpp')):
        content = path.read_text(encoding='utf-8')
        for match in re.finditer(
            r'^HLE_(?:STDCALL|FASTCALL|CDECL|WRAP)\((\w+)[^\n{]*\)|'
            r'^X86_FUNC\(GUEST\((\w+)\)\)|'
            r'^(BUFFER|INIT_BUFFER|STREAM|DEVICE)\((\w+),[^\n{]*\)|'
            r'^COMPLEX_STATE\((\w+),[^\n]*\)|'
            r'^HLE_ABI_\([^,]+,\s*[^,]+,\s*"(\w+)"',
            content, re.MULTILINE,
        ):
            name = match[1] or match[2] or match[6]
            if not name and match[5]:
                name = f'D3DDevice_SetRenderState_{match[5]}'
            if not name:
                prefix = {
                    'BUFFER': 'IDirectSoundBuffer',
                    'INIT_BUFFER': 'IDirectSoundBuffer',
                    'STREAM': 'CDirectSoundStream',
                    'DEVICE': 'IDirectSound',
                }[match[3]]
                name = f'{prefix}_{match[4]}'
            hle[name] = entry('hle', name, (path, content), match)
    # Mark symbols wired through runtime_bindings.inc without a direct host body (guest-executed).
    bindings_file = sdk / 'tools/recomp/runtime_bindings.inc'
    bound_names = set()
    if bindings_file.exists():
        bound_names = set(re.findall(r'^HLE_SYMBOL\((\w+)\)', bindings_file.read_text(encoding='utf-8'), re.MULTILINE))
    for name, row in hle.items():
        row['signature_builds'] = sorted(builds.get(name, ()))
        if name in ltcg_builds:
            row['ltcg_builds'] = sorted(ltcg_builds[name])
        if name in bound_names:
            row['bound'] = True
            if row['status'] == MISSING:
                row['status'] = 'guest_or_indirect'
    return kernel, hle


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    kernel, hle = inventory()
    print(json.dumps({'kernel': sorted(kernel.values(), key=lambda row: row['ordinal']),
                      'hle': [hle[name] for name in sorted(hle)]}, indent=2))
