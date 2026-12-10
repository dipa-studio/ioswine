#!/bin/sh
# Run from the repository root. DSC is the operator's 23G90 main cache file.
set -eu
src=gpu/metal-plugin
out=build/metal-plugin
bundle=$out/IOSwineMetal.bundle
exe=$bundle/IOSwineMetal
cc=${HOST_CLANG:-clang}
dsc=${DSC:-vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e}
if [ ! -f "$dsc" ]; then
    common=$(git rev-parse --git-common-dir 2>/dev/null || true)
    if [ -n "$common" ] && [ -f "$common/../$dsc" ]; then dsc=$common/../$dsc; fi
fi
make DSC="$dsc" metal-plugin "$out/factory-probe" loader-plugin-test
for mode in plain sanitized; do
    flags=
    if [ "$mode" = sanitized ]; then flags='-fsanitize=address,undefined -fno-sanitize-recover=all'; fi
    "$cc" -std=c11 -Wall -Wextra -Werror -O1 -g -pthread $flags "$src/host_test.c" "$src/pixels.c" "$src/wire.c" "$src/wire087.c" -o "$out/$mode"
    "$out/$mode"
done
python3 "$src/protocol_coverage.py" check "$src/mtl23g90-methods.txt" "$out/plugin.o" "$src/IOSwineMetal.m" \
    "$src/protocol_gaps.txt" | tail -n 1
llvm-objdump --macho --private-header "$exe" | grep -E 'MH_MAGIC_64 +ARM64 +ALL .* BUNDLE .* TWOLEVEL'
llvm-objdump --macho --chained-fixups "$exe" > "$out/chains.txt"
grep -F 'LC_DYLD_CHAINED_FIXUPS' "$out/chains.txt"
grep -E 'imports_count|pointer_format' "$out/chains.txt"
llvm-nm -um "$exe" > "$out/imports.txt"
for name in 'OBJC_CLASS_$__MTLDevice' 'OBJC_METACLASS_$__MTLDevice' 'IORegistryEntryGetRegistryEntryID' \
            'IOSurfaceGetBaseAddressOfPlane' 'IOSurfaceGetBytesPerRowOfPlane' 'IOSurfaceGetSeed' 'IOSurfaceLock' 'IOSurfaceUnlock'; do
    grep -F "_$name (from " "$out/imports.txt"
done
llvm-nm -gU "$exe" | grep -F '_OBJC_CLASS_$_IOSwineMetalDevice'
llvm-nm -um "$out/factory-probe" | grep -E 'MTL(CreateSystemDefaultDevice|CopyAllDevices) \(from Metal\)'
python3 - "$bundle" <<'PY'
import pathlib, plistlib, re, struct, subprocess, sys
bundle = pathlib.Path(sys.argv[1])
info = plistlib.loads((bundle / 'Info.plist').read_bytes())
assert (info['CFBundlePackageType'], info['NSPrincipalClass'], info['CFBundleExecutable']) == ('BNDL','IOSwineMetalDevice','IOSwineMetal')
exe = bundle / info['CFBundleExecutable']
raw = exe.read_bytes()
pos = 32
build = None
for _ in range(struct.unpack_from('<I', raw, 16)[0]):
    cmd, length = struct.unpack_from('<II', raw, pos)
    if cmd == 0x32: build = struct.unpack_from('<III', raw, pos+8)
    pos += length
assert build == (2, 17 << 16, 17 << 16), build
deps = {s.split(' (')[0].strip() for s in subprocess.check_output(['llvm-objdump','--macho','--dylibs-used',exe], text=True).splitlines()[1:]}
fw = '/System/Library/Frameworks/'
assert deps == {fw+n+'.framework/'+n for n in ['CoreFoundation','Foundation','IOSurface','Metal']} | {fw+'IOKit.framework/Versions/A/IOKit','/usr/lib/libobjc.A.dylib','/usr/lib/libSystem.B.dylib'}, deps
print('Info.plist, iOS min/sdk 17.0, seven cached dependencies OK')
# Use the relocatable method lists: LLVM can resolve both their type strings
# and IMP names before the linker encodes them as chained fixups.
metadata = subprocess.check_output(['llvm-objdump','--macho','--objc-meta-data',bundle.parent/'plugin.o'], text=True)
methods = {name: abi for abi, name in re.findall(r'^\s*types [^\n]* (\S+)\n\s*imp -\[([^\n]+)\]$', metadata, re.M)}
for name, abi in {
    'IOSwineMetalDevice supportsFeatureSet:': 'B24@0:8Q16',
    'IOSwineMetalDevice newHeapWithDescriptor:': '@24@0:8@16',
    'IOSwineMetalHeap newTextureWithDescriptor:offset:': '@32@0:8@16Q24',
    'IOSwineMetalHeap newBufferWithLength:options:offset:': '@40@0:8Q16Q24Q32',
    'IOSwineMetalDevice newComputePipelineStateWithFunction:options:reflection:error:': '@48@0:8@16Q24^@32^@40',
    'IOSwineMetalCommandBuffer computeCommandEncoderWithDispatchType:': '@24@0:8Q16',
    'IOSwineMetalComputeEncoder dispatchThreads:threadsPerThreadgroup:': 'v64@0:8{?=QQQ}16{?=QQQ}40',
    'IOSwineMetalComputeEncoder dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:': 'v56@0:8@16Q24{?=QQQ}32',
    'IOSwineMetalDevice minimumTextureBufferAlignmentForPixelFormat:': 'Q24@0:8Q16',
    'IOSwineMetalDevice newBufferWithBytesNoCopy:length:options:deallocator:': '@48@0:8^v16Q24Q32@?40',
    'IOSwineMetalDevice newTextureWithBytesNoCopy:length:descriptor:deallocator:': '@48@0:8^v16Q24@32@?40',
    'IOSwineMetalDevice sharedMemorySize': 'Q16@0:8',
    'IOSwineMetalDevice dedicatedMemorySize': 'Q16@0:8',
    'IOSwineMetalDevice currentAllocatedSize': 'Q16@0:8',
    'IOSwineMetalDevice heapTextureSizeAndAlignWithDescriptor:': '{?=QQ}24@0:8@16',
    'IOSwineMetalDevice heapBufferSizeAndAlignWithLength:options:': '{?=QQ}32@0:8Q16Q24',
    'IOSwineMetalDevice newRenderPipelineStateWithDescriptor:options:reflection:error:': '@48@0:8@16Q24^@32^@40',
    'IOSwineMetalDevice newRenderPipelineStateWithDescriptor:completionHandler:': 'v32@0:8@16@?24',
    'IOSwineMetalDevice newRenderPipelineStateWithDescriptor:options:completionHandler:': 'v40@0:8@16Q24@?32',
    'IOSwineMetalLibrary functionNames': '@16@0:8',
    'IOSwineMetalLibrary newFunctionWithName:constantValues:error:': '@40@0:8@16@24^@32',
    'IOSwineMetalLibrary newFunctionWithName:constantValues:completionHandler:': 'v40@0:8@16@24@?32',
    'IOSwineMetalLibrary newFunctionWithDescriptor:error:': '@32@0:8@16^@24',
    'IOSwineMetalLibrary newFunctionWithDescriptor:completionHandler:': 'v32@0:8@16@?24',
    'IOSwineMetalCommandQueue getGPUPriority': 'Q16@0:8',
    'IOSwineMetalCommandQueue getBackgroundGPUPriority': 'Q16@0:8',
    'IOSwineMetalCommandQueue setGPUPriority:': 'B24@0:8Q16',
    'IOSwineMetalCommandQueue setGPUPriority:offset:': 'B28@0:8Q16S24',
    'IOSwineMetalCommandQueue setBackgroundGPUPriority:': 'B24@0:8Q16',
    'IOSwineMetalCommandQueue setBackgroundGPUPriority:offset:': 'B28@0:8Q16S24',
    'IOSwineMetalCommandQueue commandBufferWithDescriptor:': '@24@0:8@16',
    'IOSwineMetalCommandQueue commandBufferWithUnretainedReferences': '@16@0:8',
    'IOSwineMetalCommandQueue finish': 'v16@0:8',
    'IOSwineMetalCommandBuffer enqueue': 'v16@0:8',
    'IOSwineMetalCommandBuffer addScheduledHandler:': 'v24@0:8@?16',
    'IOSwineMetalCommandBuffer addCompletedHandler:': 'v24@0:8@?16',
    'IOSwineMetalCommandBuffer waitUntilScheduled': 'v16@0:8',
    'IOSwineMetalCommandBuffer commitAndWaitUntilSubmitted': 'B16@0:8',
    'IOSwineMetalCommandBuffer presentDrawable:atTime:': 'v32@0:8@16d24',
    'IOSwineMetalCommandBuffer encodeSignalEvent:value:': 'v32@0:8@16Q24',
    'IOSwineMetalCommandBuffer protectionOptions': 'Q16@0:8',
    'IOSwineMetalCommandBuffer setProtectionOptions:': 'v24@0:8Q16',
    'IOSwineMetalCommandBuffer setResponsibleTaskIDs:count:': 'v28@0:8r^I16I24',
    'IOSwineMetalCommandBuffer userDictionary': '@16@0:8',
    'IOSwineMetalBuffer newTextureWithDescriptor:offset:bytesPerRow:': '@40@0:8@16Q24Q32',
    'IOSwineMetalBuffer newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:': '@48@0:8@16Q24Q32Q40',
    'IOSwineMetalBuffer allocatedSize': 'Q16@0:8',
    'IOSwineMetalBuffer hazardTrackingMode': 'Q16@0:8',
    'IOSwineMetalBuffer setPurgeableState:': 'Q24@0:8Q16',
    'IOSwineMetalBuffer setOwnerWithIdentity:': 'i20@0:8I16',
    'IOSwineMetalTexture getBytes:bytesPerRow:fromRegion:mipmapLevel:': 'v88@0:8^v16Q24{?={?=QQQ}{?=QQQ}}32Q80',
    'IOSwineMetalTexture getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:': 'v104@0:8^v16Q24Q32{?={?=QQQ}{?=QQQ}}40Q88Q96',
    'IOSwineMetalTexture replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:': 'v104@0:8{?={?=QQQ}{?=QQQ}}16Q64Q72r^v80Q88Q96',
    'IOSwineMetalTexture newTextureViewWithPixelFormat:': '@24@0:8Q16',
    'IOSwineMetalTexture newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:': '@68@0:8Q16Q24{_NSRange=QQ}32{_NSRange=QQ}48{?=CCCC}64',
    'IOSwineMetalTexture gpuResourceID': '{MTLResourceID=Q}16@0:8',
    'IOSwineMetalTexture swizzle': '{?=CCCC}16@0:8',
    'IOSwineMetalTexture setPurgeableState:': 'Q24@0:8Q16',
    'IOSwineMetalRenderEncoder setVertexBufferOffset:atIndex:': 'v32@0:8Q16Q24',
    'IOSwineMetalRenderEncoder setFragmentBufferOffset:atIndex:': 'v32@0:8Q16Q24',
    'IOSwineMetalRenderEncoder setDepthStencilState:': 'v24@0:8@16',
    'IOSwineMetalRenderEncoder setStencilReferenceValue:': 'v20@0:8I16',
    'IOSwineMetalRenderEncoder setStencilFrontReferenceValue:backReferenceValue:': 'v24@0:8I16I20',
    'IOSwineMetalRenderEncoder drawPrimitives:vertexStart:vertexCount:instanceCount:': 'v48@0:8Q16Q24Q32Q40',
    'IOSwineMetalRenderEncoder drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:': 'v64@0:8Q16Q24Q32@40Q48Q56',
    'IOSwineMetalRenderEncoder drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:': 'v56@0:8Q16Q24Q32@40Q48',
    'IOSwineMetalRenderEncoder drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:': 'v56@0:8Q16Q24Q32Q40Q48',
    'IOSwineMetalRenderEncoder drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:': 'v80@0:8Q16Q24Q32@40Q48Q56q64Q72',
    'IOSwineMetalRenderEncoder setCullMode:': 'v24@0:8Q16',
    'IOSwineMetalRenderEncoder setFrontFacingWinding:': 'v24@0:8Q16',
    'IOSwineMetalRenderEncoder setTriangleFillMode:': 'v24@0:8Q16',
    'IOSwineMetalRenderEncoder setVertexTexture:atIndex:': 'v32@0:8@16Q24',
    'IOSwineMetalRenderEncoder setVertexSamplerState:atIndex:': 'v32@0:8@16Q24',
    'IOSwineMetalRenderEncoder setVertexTextures:withRange:': 'v40@0:8r^@16{_NSRange=QQ}24',
    'IOSwineMetalRenderEncoder setFragmentTextures:withRange:': 'v40@0:8r^@16{_NSRange=QQ}24',
    'IOSwineMetalRenderEncoder setVertexSamplerStates:withRange:': 'v40@0:8r^@16{_NSRange=QQ}24',
    'IOSwineMetalRenderEncoder setFragmentSamplerStates:withRange:': 'v40@0:8r^@16{_NSRange=QQ}24',
    'IOSwineMetalRenderEncoder setVertexBuffers:offsets:withRange:': 'v48@0:8r^@16r^Q24{_NSRange=QQ}32',
    'IOSwineMetalRenderEncoder setScissorRect:': 'v48@0:8{?=QQQQ}16',
    'IOSwineMetalRenderEncoder setScissorRects:count:': 'v32@0:8r^{?=QQQQ}16Q24',
    'IOSwineMetalRenderEncoder setViewport:': 'v64@0:8{?=dddddd}16',
    'IOSwineMetalRenderEncoder setViewports:count:': 'v32@0:8r^{?=dddddd}16Q24',
    'IOSwineMetalRenderEncoder setDepthBias:slopeScale:clamp:': 'v28@0:8f16f20f24',
    'IOSwineMetalRenderEncoder setDepthClipMode:': 'v24@0:8Q16',
    'IOSwineMetalRenderEncoder useResource:usage:': 'v32@0:8@16Q24',
    'IOSwineMetalRenderEncoder useResource:usage:stages:': 'v40@0:8@16Q24Q32',
    'IOSwineMetalRenderEncoder useResources:count:usage:': 'v40@0:8r^@16Q24Q32',
    'IOSwineMetalRenderEncoder useResources:count:usage:stages:': 'v48@0:8r^@16Q24Q32Q40',
    'IOSwineMetalRenderEncoder useHeap:': 'v24@0:8@16',
    'IOSwineMetalRenderEncoder useHeap:stages:': 'v32@0:8@16Q24',
    'IOSwineMetalRenderEncoder useHeaps:count:': 'v32@0:8r^@16Q24',
    'IOSwineMetalRenderEncoder useHeaps:count:stages:': 'v40@0:8r^@16Q24Q32',
    'IOSwineMetalRenderEncoder setColorStoreAction:atIndex:': 'v32@0:8Q16Q24',
    'IOSwineMetalRenderEncoder setDepthStoreAction:': 'v24@0:8Q16',
    'IOSwineMetalRenderEncoder setStencilStoreAction:': 'v24@0:8Q16',
    'IOSwineMetalRenderEncoder memoryBarrierWithScope:afterStages:beforeStages:': 'v40@0:8Q16Q24Q32',
    'IOSwineMetalRenderEncoder memoryBarrierWithResources:count:afterStages:beforeStages:': 'v48@0:8r^@16Q24Q32Q40',
    'IOSwineMetalRenderEncoder updateFence:afterStages:': 'v32@0:8@16Q24',
    'IOSwineMetalRenderEncoder waitForFence:beforeStages:': 'v32@0:8@16Q24',
    'IOSwineMetalBlitEncoder copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:': 'v120@0:8@16Q24Q32Q40{?=QQQ}48@72Q80Q88{?=QQQ}96',
    'IOSwineMetalBlitEncoder copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:': 'v136@0:8@16Q24Q32{?=QQQ}40{?=QQQ}64@88Q96Q104{?=QQQ}112',
    'IOSwineMetalBlitEncoder generateMipmapsForTexture:': 'v24@0:8@16',
    'IOSwineMetalBlitEncoder fillBuffer:range:value:': 'v44@0:8@16{_NSRange=QQ}24C40',
    'IOSwineMetalDevice newDepthStencilStateWithDescriptor:': '@24@0:8@16',
    'IOSwineMetalDevice newFence': '@16@0:8',
    'IOSwineMetalDevice newEvent': '@16@0:8',
    'IOSwineMetalDevice newSharedEvent': '@16@0:8',
    'IOSwineMetalDevice newLibraryWithSource:options:error:': '@40@0:8@16@24^@32',
}.items():
    assert methods.get(name) == abi, (name, methods.get(name), abi)
print('Metal render, compute, resource and heap instance method ABIs OK')
probe_raw = (bundle.parent / 'factory-probe').read_bytes()
for sel in [
    'methodForSelector:',
    'setScissorRect:',
    'drawPrimitives:vertexStart:vertexCount:instanceCount:',
    'drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:',
    'setDepthStencilState:',
    'setStencilReferenceValue:',
    'userDictionary',
    'setProtectionOptions:',
    'protectionOptions',
    'setResponsibleTaskIDs:count:',
    'newRenderPipelineStateWithDescriptor:completionHandler:',
    'newRenderPipelineStateWithDescriptor:options:completionHandler:',
    'newRenderPipelineStateWithDescriptor:options:reflection:error:',
    'newFunctionWithDescriptor:completionHandler:',
    'newFunctionWithName:constantValues:error:',
    'functionNames',
]:
    assert sel.encode() + b'\0' in probe_raw, sel
print('factory-probe selector & IMP call sites OK')
compiler_cstr = subprocess.check_output(['llvm-objdump','--macho','-s','--section','__TEXT,__cstring',bundle.parent/'compiler.o'], text=True)
for needle in [
    '/System/Library/PrivateFrameworks/GPUCompiler.framework/Libraries/libGPUCompilerImplLazy.dylib',
    '/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32023/MTLCompiler',
    'MTLCodeGenServiceCreate',
    'MTLCodeGenServiceBuildRequest',
    '-fmodules-cache-path=',
]:
    assert needle in compiler_cstr, needle
print('MTLCompiler 32023 preload and request ABI strings OK')
PY
root=$out/preflight-root
install -Dm755 "$exe" "$root/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal"
"$cc" -std=gnu11 -Wall -Wextra -Werror -O1 -g -pthread -DIOSWINE_LOADER_HOST_TEST \
    -ffunction-sections -fdata-sections -Itests/host/loader-plugin -Iloader -Wl,--gc-sections \
    "$src/preflight.c" loader/dyld_apis.c loader/macho.c loader/plugin.c tests/host/loader-plugin/pac_test.c loader/dsc_path.c \
    loader/swift_opt.c loader/objc_opt.c -o "$out/preflight"
"$out/preflight" "$dsc" "$root"
