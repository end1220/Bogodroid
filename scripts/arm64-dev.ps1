#requires -Version 7.0
[CmdletBinding()]
param(
    [ValidateRange(1,32)][int]$Jobs = 12,
    [switch]$Smoke,
    [string]$GameRoot = (Join-Path $PSScriptRoot '..\..\LinuxArmPorts\fivehearts_port_stage\FiveHearts')
)
$ErrorActionPreference = 'Stop'
$image = 'dropbeak-gles-dev:local'
$container = 'GlES_Dev'
function Invoke-CheckedDocker {
    & docker @args
    if ($LASTEXITCODE) { throw "Docker failed ($LASTEXITCODE) $($args[0])" }
}
Push-Location (Join-Path $PSScriptRoot '..')
try {
    $root = (Get-Location).Path
    $out = Join-Path $root 'build-arm64-dev'
    $obj = Join-Path $out 'obj'
    $target = '/workspace/Bogodroid/build-anbernic-rel'
    if (!(Test-Path 'tomlplusplus/vendor/json.hpp')) { throw 'Run git submodule update --init tomlplusplus' }
    New-Item -ItemType Directory -Force $obj,"$out/empty" | Out-Null
    $cached = Invoke-CheckedDocker image ls -q $image
    if (!$cached) {
        Invoke-CheckedDocker build --platform linux/arm64 -t $image -f Dockerfile.arm64-dev "$out/empty"
    }
    $existing = Invoke-CheckedDocker container ls -a --filter "name=^/$container$" --format '{{.Names}}'
    if ($existing) {
        $info = (Invoke-CheckedDocker container inspect $container | ConvertFrom-Json)[0]
        $mount = $info.Mounts | Where-Object Destination -eq $target
        $imageId = Invoke-CheckedDocker image inspect $image --format '{{.Id}}'
        if ($info.Image -ne $imageId -or ($mount.Source -replace '/', '\') -ne $obj) {
            throw "$container already exists with a different image or output mount. Keep it intact and rename it before rebuilding."
        }
        if (!$info.State.Running) { Invoke-CheckedDocker start $container }
    } else {
        Invoke-CheckedDocker run -d --platform linux/arm64 --name $container --mount "type=bind,source=$obj,target=$target" $image
    }
    # Keep the source copy in Linux. Do not send host builds or game payloads to Docker.
    tar.exe -cf "$out/src.tar" CMakeLists.txt cmake javastubs libjnivm loader platform projects/unityloader thunks tomlplusplus/include tomlplusplus/vendor
    if ($LASTEXITCODE) { throw 'Source archive failed' }
    Invoke-CheckedDocker cp "$out/src.tar" "${container}:/tmp/src.tar"
    Invoke-CheckedDocker exec $container bash -ec 'tar -xf /tmp/src.tar && rm /tmp/src.tar'
    Invoke-CheckedDocker exec $container cmake -S . -B build-anbernic-rel -G Ninja `
        '-DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake' '-DCMAKE_BUILD_TYPE=RelWithDebInfo' `
        '-DBD_ENABLE_LOG=ON' '-DBD_ENABLE_TRACE=OFF' '-DBD_ENABLE_VERBOSE=OFF' '-DIL2CPP_TRACE=OFF' '-DJNIVM_ENABLE_RETURN_NON_ZERO=OFF'
    Invoke-CheckedDocker exec $container cmake --build build-anbernic-rel "-j$Jobs" --target unityloader
    Invoke-CheckedDocker exec $container bash -ec 'cd build-anbernic-rel; file unityloader; readelf -h unityloader | grep AArch64; sha256sum unityloader'
    if ($Smoke) {
        $game = (Resolve-Path $GameRoot).Path
        $run = Join-Path $out ('run-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
        New-Item -ItemType Directory -Path "$run/cache","$run/conf/FiveHearts/AssetBundles" | Out-Null
        Write-Host "Run output: $run"
        Invoke-CheckedDocker run --rm --platform linux/arm64 --network none `
            --mount "type=bind,src=$run,dst=/game" `
            --mount "type=bind,src=$game/gamedata,dst=/game/gamedata,readonly" `
            --mount "type=bind,src=$game/conf/FiveHearts/AssetBundles,dst=/game/conf/FiveHearts/AssetBundles,readonly" `
            --mount "type=bind,src=$obj/unityloader,dst=/boot/unityloader,readonly" `
            --mount "type=bind,src=$root/configs/fivehearts.toml,dst=/boot/fivehearts.toml,readonly" `
            --mount "type=bind,src=$root/scripts/fivehearts,dst=/work/scripts/fivehearts,readonly" `
            $image bash /work/scripts/fivehearts/arm64-smoke.sh | Tee-Object "$run/result.txt"
    }
} finally { Pop-Location }
