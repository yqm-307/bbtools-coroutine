<#
.SYNOPSIS
    源码构建锁定版 Boost 1.90.0（仅 context 组件）到私有前缀，供 Windows MSVC x64 CI 与本地验证使用。

.DESCRIPTION
    与 scripts/ci/prepare_boost.sh 同源同值：
      BOOST_VERSION = 1.90.0
      BOOST_SHA256  = 5e93d582aff26868d581a52ae78c7d8edf3f3064742c6e77901a1f18a437eea9
      BOOST_LIBS    = context

    安全与隔离约束（与 Linux 版对齐）：
    - 目标 Prefix 若已存在（含空目录或重解析点）一律 fail-closed 拒绝覆盖；父路径链不得包含重解析点。
    - 仅缓存原始源码归档（环境变量 BOOST_SOURCE_CACHE），命中后仍校验副本 SHA256；缓存故障退回下载。
    - 使用完整 GUID 在私有 staging 目录构建并校验 version.hpp 与 context 产物，再用
      [System.IO.Directory]::Move 原子发布；仅清理本次运行实际创建的临时目录/文件。
    - 显式启用 cxxflags="/EHs /EHc- /GL-"（满足 Boost.Context x64 fcontext 汇编与异常模型要求）。
    - 默认构建 variant=release,debug（因仓内 tests 子目录当前以 Debug 模式配置，避免 MSVC LNK2038 CRT 失配）。

.EXAMPLE
    .\scripts\ci\prepare_boost.ps1 -Prefix C:\boost-prefix -Jobs 4
    .\scripts\ci\prepare_boost.ps1 -PrintPlan
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [string]$Prefix = "",

    [int]$Jobs = [Math]::Max(2, [int]([Environment]::ProcessorCount / 2)),

    [string]$Variant = "release,debug",

    [switch]$PrintPlan
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$BoostVersion    = "1.90.0"
$BoostSha256     = "5e93d582aff26868d581a52ae78c7d8edf3f3064742c6e77901a1f18a437eea9"
$BoostLibs       = "context"
$BoostVersionNum = 109000  # 1*100000 + 90*100 + 0
$VUs             = $BoostVersion.Replace(".", "_")
$ArchiveName     = "boost_${VUs}.tar.gz"
$ArchiveUrl      = "https://archives.boost.io/release/${BoostVersion}/source/${ArchiveName}"

function Write-Log {
    param([string]$Message)
    Write-Host "[prepare-boost] $Message"
}

function Fail {
    param([string]$Message, [int]$Code = 2)
    [Console]::Error.WriteLine("[prepare-boost] FATAL: $Message")
    exit $Code
}

function Test-IsReparsePoint {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    $item = Get-Item -LiteralPath $Path -Force
    return (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0)
}

function Assert-NoReparseAncestors {
    param([string]$Path, [string]$Label)
    $current = [System.IO.Path]::GetFullPath($Path)
    while ($true) {
        if ((Test-Path -LiteralPath $current) -and (Test-IsReparsePoint $current)) {
            Fail "$Label 路径链包含重解析点/符号链接: $current" 2
        }
        $parent = Split-Path -Parent $current
        if ([string]::IsNullOrEmpty($parent) -or $parent -eq $current) {
            break
        }
        $current = $parent
    }
}

function Test-Sha256 {
    param([string]$FilePath, [string]$Expected)
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $FilePath).Hash.ToLowerInvariant()
    return ($actual -eq $Expected.ToLowerInvariant())
}

function Show-LogTail {
    param([string]$LogPath, [int]$Tail = 60)
    if (Test-Path -LiteralPath $LogPath) {
        $errs = @(Select-String -Path $LogPath -Pattern '(?i)(failed|\berror\b|\bfatal\b|\bC\d{4}:|\bLNK\d{4}:|\bD\d{4}:|missing)' | Select-Object -First 80)
        if ($errs.Count -gt 0) {
            [Console]::Error.WriteLine("[prepare-boost] --- $LogPath (matched errors, first $($errs.Count)) ---")
            $errs | ForEach-Object { [Console]::Error.WriteLine("$($_.LineNumber): $($_.Line)") }
        }
        [Console]::Error.WriteLine("[prepare-boost] --- $LogPath (last $Tail lines) ---")
        Get-Content -LiteralPath $LogPath -Tail $Tail | ForEach-Object { [Console]::Error.WriteLine($_) }
    }
}

if ($PrintPlan) {
    Write-Output "boost_version=$BoostVersion"
    Write-Output "boost_sha256=$BoostSha256"
    Write-Output "boost_libs=$BoostLibs"
    Write-Output "boost_version_num=$BoostVersionNum"
    Write-Output "archive_url=$ArchiveUrl"
    Write-Output "variant=$Variant"
    exit 0
}

if ([string]::IsNullOrWhiteSpace($Prefix)) {
    Fail "缺少目标前缀 -Prefix"
}
if ($Jobs -lt 1) {
    Fail "-Jobs 必须为正整数"
}
if (Test-Path -LiteralPath $Prefix) {
    Fail "目标前缀已存在，拒绝覆盖: $Prefix"
}

$ResolvedPrefix = [System.IO.Path]::GetFullPath($Prefix)
$ParentDir = Split-Path -Parent $ResolvedPrefix
Assert-NoReparseAncestors -Path $ParentDir -Label "目标前缀父目录"
if (-not (Test-Path -LiteralPath $ParentDir)) {
    New-Item -ItemType Directory -Path $ParentDir -Force | Out-Null
}

$Nonce          = [Guid]::NewGuid().ToString("N")
$Staging        = "${ResolvedPrefix}.tmp.${Nonce}"
$Work           = Join-Path ([System.IO.Path]::GetTempPath()) "bbt-boost-src-${Nonce}"
$StagingCreated = $false
$WorkCreated    = $false
$TmpCache       = $null

if (Test-Path -LiteralPath $Staging) {
    Fail "staging 目录意外已存在: $Staging" 2
}
if (Test-Path -LiteralPath $Work) {
    Fail "临时工作目录意外已存在: $Work" 2
}

try {
    New-Item -ItemType Directory -Path $Staging -ErrorAction Stop | Out-Null
    $StagingCreated = $true
    New-Item -ItemType Directory -Path $Work -ErrorAction Stop | Out-Null
    $WorkCreated = $true

    $WorkArchive = Join-Path $Work $ArchiveName
    $CacheDir = $env:BOOST_SOURCE_CACHE
    $CachedArchive = $null
    if (-not [string]::IsNullOrWhiteSpace($CacheDir)) {
        try {
            $resolvedCache = [System.IO.Path]::GetFullPath($CacheDir)
            $hasReparse = $false
            $cur = $resolvedCache
            while ($true) {
                if ((Test-Path -LiteralPath $cur) -and (Test-IsReparsePoint $cur)) {
                    $hasReparse = $true
                    break
                }
                $p = Split-Path -Parent $cur
                if ([string]::IsNullOrEmpty($p) -or $p -eq $cur) { break }
                $cur = $p
            }
            if ($hasReparse) {
                Write-Log "警告：BOOST_SOURCE_CACHE 路径链包含重解析点/符号链接，忽略源码缓存"
            } else {
                $candidate = Join-Path $resolvedCache $ArchiveName
                if ((Test-Path -LiteralPath $candidate) -and (Test-IsReparsePoint $candidate)) {
                    Write-Log "警告：源码缓存条目是重解析点/符号链接，忽略源码缓存"
                } else {
                    $CachedArchive = $candidate
                    $CacheDir = $resolvedCache
                }
            }
        } catch {
            Write-Log "警告：解析 BOOST_SOURCE_CACHE 失败，忽略源码缓存: $($_.Exception.Message)"
        }
    }

    $FromCache = $false
    if ($CachedArchive -and (Test-Path -LiteralPath $CachedArchive -PathType Leaf)) {
        try {
            if (Test-Sha256 -FilePath $CachedArchive -Expected $BoostSha256) {
                Copy-Item -LiteralPath $CachedArchive -Destination $WorkArchive -Force
                if (Test-Sha256 -FilePath $WorkArchive -Expected $BoostSha256) {
                    Write-Log "命中源码缓存（sha256 已校验，跳过下载）: $CachedArchive"
                    $FromCache = $true
                } else {
                    Write-Log "警告：源码缓存副本 sha256 不符，改为下载"
                    Remove-Item -LiteralPath $WorkArchive -Force -ErrorAction SilentlyContinue
                }
            } else {
                Write-Log "警告：源码缓存 sha256 不符，丢弃并重新下载"
            }
        } catch {
            Write-Log "警告：读取源码缓存失败，改为下载: $($_.Exception.Message)"
            Remove-Item -LiteralPath $WorkArchive -Force -ErrorAction SilentlyContinue
        }
    }

    if (-not $FromCache) {
        Write-Log "下载 $ArchiveUrl（sha256 校验 fail-closed）"
        Invoke-WebRequest -Uri $ArchiveUrl -OutFile $WorkArchive -UseBasicParsing
        if (-not (Test-Sha256 -FilePath $WorkArchive -Expected $BoostSha256)) {
            Fail "Boost 归档 sha256 不符（拒绝继续）" 3
        }
        if ($CachedArchive) {
            try {
                if (-not (Test-Path -LiteralPath $CacheDir)) {
                    New-Item -ItemType Directory -Path $CacheDir -Force | Out-Null
                }
                $TmpCache = "${CachedArchive}.tmp.${Nonce}"
                Copy-Item -LiteralPath $WorkArchive -Destination $TmpCache -Force
                Move-Item -LiteralPath $TmpCache -Destination $CachedArchive -Force
                $TmpCache = $null
                Write-Log "已回写源码缓存: $CachedArchive"
            } catch {
                Write-Log "警告：源码缓存回写失败（不影响本次构建）: $($_.Exception.Message)"
            }
        }
    }

    $BoostSrc = Join-Path $Work "boost"
    New-Item -ItemType Directory -Path $BoostSrc | Out-Null
    Write-Log "解压 $ArchiveName"
    & tar -xzf $WorkArchive -C $BoostSrc --strip-components=1
    if ($LASTEXITCODE -ne 0) {
        Fail "tar 解压 Boost 归档失败（exit=$LASTEXITCODE）" 3
    }

    $BootstrapLog = Join-Path $Work "bootstrap.log"
    $B2Log        = Join-Path $Work "b2.log"
    $UserConfig   = Join-Path $Work "user-config.jam"
    $NoopSetupBat = Join-Path $Work "msvc-noop-setup.bat"
    $ClCmd = Get-Command cl.exe -ErrorAction SilentlyContinue
    if (-not $ClCmd) {
        Fail "PATH 中未找到 cl.exe，请先在 MSVC x64 Developer 环境下运行本脚本" 4
    }
    $ClPathJam = $ClCmd.Source.Replace('\', '/')
    $NoopSetupJam = $NoopSetupBat.Replace('\', '/')
    "@echo off" | Set-Content -LiteralPath $NoopSetupBat -Encoding ascii
    # Boost 1.90.0 msvc.jam 最高仅识别到 14.3/14.4（留空会在 14.52 上回退为 6.0），
    # 且默认 <rewrite-setup-scripts>on 会重写 vcvars 并生成 msvc-setup.nup（VS 18 下易失败跳过所有目标）。
    # 这里已由调用方激活 MSVC x64 Developer 环境，故显式关闭 setup 重写并指向空 setup 批处理。
    $MsvcToolsetVer = if ($ClPathJam -match '/MSVC/14\.1\d*\.') {
        "14.1"
    } elseif ($ClPathJam -match '/MSVC/14\.2\d*\.') {
        "14.2"
    } elseif ($ClPathJam -match '/MSVC/14\.[3-9]\d*\.') {
        "14.3"
    } else {
        Fail "无法从 cl.exe 路径识别受支持的 MSVC v14x 版本: $ClPathJam" 4
    }
    "using msvc : $MsvcToolsetVer : `"$ClPathJam`" : <rewrite-setup-scripts>off <setup-amd64>`"$NoopSetupJam`" ;" |
        Set-Content -LiteralPath $UserConfig -Encoding ascii

    Push-Location $BoostSrc
    try {
        Write-Log "bootstrap.bat msvc（使用已激活的 $ClPathJam，toolset=msvc-$MsvcToolsetVer）"
        & .\bootstrap.bat msvc *> $BootstrapLog
        if ($LASTEXITCODE -ne 0) {
            Show-LogTail -LogPath $BootstrapLog
            Fail "bootstrap.bat msvc 失败（exit=$LASTEXITCODE）" 4
        }

        Write-Log "b2 install（-j$Jobs, toolset=msvc-$MsvcToolsetVer, address-model=64, variant=$Variant, link=static,shared）"
        & .\b2.exe `
            "-j$Jobs" `
            "--user-config=$UserConfig" `
            "toolset=msvc-$MsvcToolsetVer" `
            "address-model=64" `
            "variant=$Variant" `
            "link=static,shared" `
            "runtime-link=shared" `
            "threading=multi" `
            "cxxstd=17" `
            'cxxflags=/EHs /EHc- /GL-' `
            "--with-$BoostLibs" `
            "--prefix=$Staging" `
            install *> $B2Log
        if ($LASTEXITCODE -ne 0) {
            Show-LogTail -LogPath $B2Log
            Fail "b2 install 失败（exit=$LASTEXITCODE）" 4
        }
    } finally {
        Pop-Location
    }

    $VersionHeaders = @(Get-ChildItem -Path (Join-Path $Staging "include") -Filter "version.hpp" -Recurse |
        Where-Object { $_.FullName -like "*\boost\version.hpp" })
    if ($VersionHeaders.Count -eq 0) {
        Show-LogTail -LogPath $B2Log
        Fail "缺 Boost version.hpp" 4
    }
    $VersionLine = Select-String -Path $VersionHeaders[0].FullName -Pattern '^\s*#define\s+BOOST_VERSION\s+(\d+)\s*$' |
        Select-Object -First 1
    if (-not $VersionLine -or [int]$VersionLine.Matches[0].Groups[1].Value -ne $BoostVersionNum) {
        Fail "Boost 版本不符（期望 $BoostVersionNum）" 4
    }

    $ContextLibs = @(Get-ChildItem -Path (Join-Path $Staging "lib") -Filter "*boost_context*.lib" -ErrorAction SilentlyContinue)
    if ($ContextLibs.Count -eq 0) {
        Show-LogTail -LogPath $B2Log
        Fail "缺 boost_context .lib 产物" 4
    }

    # 单次同文件系统 Directory::Move 原子发布：目标已存在时必定抛出 IOException（不嵌套移入）
    try {
        [System.IO.Directory]::Move($Staging, $ResolvedPrefix)
        $StagingCreated = $false
    } catch {
        Fail "原子发布目标前缀失败（可能已存在）: $ResolvedPrefix — $($_.Exception.Message)" 5
    }

    $FinalVersionHeaders = @(Get-ChildItem -Path (Join-Path $ResolvedPrefix "include") -Filter "version.hpp" -Recurse |
        Where-Object { $_.FullName -like "*\boost\version.hpp" })
    $FinalContextLibs = @(Get-ChildItem -Path (Join-Path $ResolvedPrefix "lib") -Filter "*boost_context*.lib" -ErrorAction SilentlyContinue)
    if ($FinalVersionHeaders.Count -eq 0 -or $FinalContextLibs.Count -eq 0) {
        Fail "发布后产物校验失败: $ResolvedPrefix" 5
    }

    Write-Log "完成：BOOST_ROOT=$ResolvedPrefix（Boost $BoostVersion，components=$BoostLibs，variant=$Variant）"
} finally {
    if ($TmpCache -and (Test-Path -LiteralPath $TmpCache)) {
        Remove-Item -LiteralPath $TmpCache -Force -ErrorAction SilentlyContinue
    }
    if ($StagingCreated -and (Test-Path -LiteralPath $Staging)) {
        Remove-Item -LiteralPath $Staging -Recurse -Force -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $Staging) {
            Write-Log "警告：未能清理 staging 目录: $Staging"
        }
    }
    if ($WorkCreated -and (Test-Path -LiteralPath $Work)) {
        Remove-Item -LiteralPath $Work -Recurse -Force -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $Work) {
            Write-Log "警告：未能清理工作目录: $Work"
        }
    }
}
