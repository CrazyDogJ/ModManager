# Invoked by the Editor module. All inputs come from the running project's request.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Request)
$ErrorActionPreference = 'Stop'
$utf8 = New-Object System.Text.UTF8Encoding($false)

function FullPath([string]$Path) {
    $full = [IO.Path]::GetFullPath($Path)
    if ($full -eq [IO.Path]::GetPathRoot($full)) { return $full }
    $full.TrimEnd('\','/')
}

function IsWithin([string]$Path, [string]$Directory) {
    $Path.Equals($Directory, [StringComparison]::OrdinalIgnoreCase) -or
        $Path.StartsWith($Directory.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)
}

function Copy-One([string]$File, [string]$Target) {
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Target))
    [IO.File]::Copy($File, $Target, $true)
}

function IsContainer([string]$File) {
    [IO.Path]::GetExtension($File) -in '.pak','.utoc','.ucas','.sig'
}

function IsEditorAsset([string]$File) {
    [IO.Path]::GetExtension($File) -in '.uasset','.umap','.uexp','.ubulk','.uptnl','.upayload','.utxt','.utxtmap'
}

function IsStageExcluded([string]$RelativeFile) {
    $RelativeFile -match '(^|[\\/])(Build|Mods|Scripts)[\\/]'
}

function Write-ContentEntries([string]$Directory, [string]$KitRelative) {
    if (![IO.Directory]::Exists($Directory)) { return }
    if ($settings.stage) { [void][IO.Directory]::CreateDirectory((Join-Path $kit $KitRelative)) }
    $pending = New-Object 'System.Collections.Generic.Stack[string]'
    $pending.Push($Directory)
    while ($pending.Count) {
        $current = $pending.Pop()
        foreach ($child in [IO.Directory]::EnumerateDirectories($current)) {
            if ($settings.stage -and (IsStageExcluded ([IO.Path]::GetFileName($child) + '/'))) { continue }
            # Another editor may be publishing into Content at the same time.
            if ([IO.Path]::GetFileName($child) -notmatch '^\.modkit-[0-9a-f]{32}$') { $pending.Push($child) }
        }
        foreach ($file in [IO.Directory]::EnumerateFiles($current)) {
            if (IsContainer $file) { continue }
            $relative = $file.Substring($Directory.Length + 1)
            $entry = ($KitRelative + '/' + $relative).Replace('\','/')
            $flags = ' -compress'
            if ($settings.rehydrate -and [IO.Path]::GetExtension($file) -in '.uasset','.umap') { $flags += ' -rehydrate' }
            $writer.WriteLine(('"{0}" "../../../ModKitProject/{1}"{2}' -f $file,$entry,$flags))
            $counts.files++
            # OS-based readers (e.g. media playback, Python and plugin tools) need loose non-assets.
            if ($settings.stage -and !(IsEditorAsset $file)) { Copy-One $file (Join-Path $kit $entry) }
        }
    }
}

function Get-StageTreeFiles([string]$Directory) {
    if (![IO.Directory]::Exists($Directory)) { return }
    $pending = New-Object 'System.Collections.Generic.Stack[string]'
    $pending.Push($Directory)
    while ($pending.Count) {
        $current = $pending.Pop()
        foreach ($child in [IO.Directory]::EnumerateDirectories($current)) {
            $leaf = [IO.Path]::GetFileName($child)
            if ((IsStageExcluded ($leaf + '/')) -or $leaf -in 'Binaries','.git','.svn','.vs','.idea','Intermediate','Saved','DerivedDataCache') { continue }
            $pending.Push($child)
        }
        foreach ($file in [IO.Directory]::EnumerateFiles($current)) {
            if ($file -match '(?i)(\.pdb|\.ipdb|\.iobj|\.exp|\.ilk|\.patch_\d+\.(exe|dll|lib)|\.pfx|\.p12|\.keystore)$') { continue }
            if ([IO.Path]::GetFileName($file) -in 'DefaultCrypto.ini','Crypto.json','SigningConfig.xml') { continue }
            $file
        }
    }
}

function Copy-Tree([string]$Directory, [string]$Target) {
    Get-StageTreeFiles $Directory | ForEach-Object {
        Copy-One $_ (Join-Path $Target $_.Substring($Directory.Length + 1))
    }
}

function Copy-Plugin($Plugin) {
    $src = FullPath $Plugin.source
    $dst = Join-Path $kit $Plugin.relative
    Copy-One (Join-Path $src ($Plugin.name + '.uplugin')) (Join-Path $dst ($Plugin.name + '.uplugin'))
    foreach ($dir in [IO.Directory]::EnumerateDirectories($src)) {
        $name = [IO.Path]::GetFileName($dir)
        if ((IsStageExcluded ($name + '/')) -or $name.StartsWith('.') -or $name -in 'Binaries','Source','Content','Intermediate','Saved','DerivedDataCache','Disabled') { continue }
        Copy-Tree $dir (Join-Path $dst $name)
    }
    Copy-Tree (Join-Path $src 'Source\ThirdParty') (Join-Path $dst 'Source\ThirdParty')
    Copy-EditorModules $src $dst $Plugin.modules
}

function Copy-EditorModules([string]$SourceDir, [string]$DestDir, $Modules) {
    $needed = @{}
    foreach ($module in $Modules) { if ($module) { $needed[$module] = $true } }
    if (!$needed.Count) { return }
    $bin = Join-Path $SourceDir 'Binaries\Win64'
    # FModuleManager also searches manifests in subdirectories of Binaries/Win64.
    if ([IO.Directory]::Exists($bin)) {
        $manifests = [IO.Directory]::EnumerateFiles($bin, 'UnrealEditor.modules', [IO.SearchOption]::AllDirectories)
        foreach ($manifest in ($manifests | Sort-Object Length)) {
            $manifestRelative = $manifest.Substring($SourceDir.Length + 1)
            if (IsStageExcluded $manifestRelative) { continue }
            $metadata = [IO.File]::ReadAllText($manifest) | ConvertFrom-Json
            if ($metadata.BuildId -ne $engineBuildId) { continue }
            $selected = [ordered]@{}
            foreach ($mapping in $metadata.Modules.PSObject.Properties) {
                if (!$needed.ContainsKey($mapping.Name)) { continue }
                $dll = [string]$mapping.Value
                if (!$dll -or [IO.Path]::IsPathRooted($dll) -or [IO.Path]::GetExtension($dll) -ne '.dll') { throw "Invalid DLL for $($mapping.Name) in $manifest" }
                $path = FullPath (Join-Path ([IO.Path]::GetDirectoryName($manifest)) $dll)
                if (!(IsWithin $path $bin)) { throw "Module DLL outside $bin in $manifest : $dll" }
                $relative = $path.Substring($SourceDir.Length + 1)
                if ((IsStageExcluded $relative) -or ![IO.File]::Exists($path)) { continue }
                Copy-One $path (Join-Path $DestDir $relative)
                $selected[$mapping.Name] = $dll
                $needed.Remove($mapping.Name)
            }
            if ($selected.Count) {
                $metadata.Modules = $selected
                $target = Join-Path $DestDir $manifestRelative
                [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
                [IO.File]::WriteAllText($target, ($metadata | ConvertTo-Json -Depth 10), $utf8)
            }
            if (!$needed.Count) { return }
        }
    }
    throw "Missing Win64 UnrealEditor DLLs for $($needed.Keys -join ', ') in $bin (BuildId $engineBuildId). Build the Development Editor target before staging."
}

function Invoke-Pak([string[]]$Arguments) {
    & $tool @Arguments "-abslog=$scratch\UnrealPak.log" '-unattended' '-nop4' 2>&1 | ForEach-Object { "$_" } | Out-File -LiteralPath "$scratch\tool-output.txt" -Encoding utf8
    if ($LASTEXITCODE -ne 0) {
        throw "UnrealPak exit $LASTEXITCODE. $((Get-Content -LiteralPath "$scratch\tool-output.txt" -Tail 15) -join [Environment]::NewLine)"
    }
}

function Find-EditorReceipt {
    $bin = Join-Path $root 'Binaries\Win64'
    # A game-specific FooEditor.target can launch the installed UnrealEditor.exe.
    $targets = @($settings.defaultEditorTarget, ($projectName + 'Editor'), 'UnrealEditor') | Where-Object { $_ } | Select-Object -Unique
    $preferred = @($targets | ForEach-Object { Join-Path $bin ($_ + '.target') })
    $candidates = @($preferred)
    if ([IO.Directory]::Exists($bin)) {
        $candidates += @([IO.Directory]::EnumerateFiles($bin, '*.target') | Sort-Object)
    }
    $editorExe = Join-Path $engine 'Binaries\Win64\UnrealEditor.exe'
    foreach ($file in ($candidates | Select-Object -Unique)) {
        if (![IO.File]::Exists($file)) { continue }
        try { $r = [IO.File]::ReadAllText($file) | ConvertFrom-Json }
        catch {
            if ($file -in $preferred) { throw "Invalid editor receipt $file : $_" }
            continue
        }
        if ($r.TargetType -ne 'Editor' -or $r.Platform -ne 'Win64' -or $r.Configuration -ne 'Development' -or !$r.Launch) { continue }
        if ($r.Version.BuildId -and $r.Version.BuildId -ne $engineBuildId) { continue }
        if ($r.Project) {
            $receiptProject = $r.Project.Replace('$(ProjectDir)', $root)
            if (![IO.Path]::IsPathRooted($receiptProject)) { $receiptProject = Join-Path $bin $receiptProject }
            if ((FullPath $receiptProject) -ne $project) { continue }
        }
        if ((FullPath ($r.Launch.Replace('$(EngineDir)', $engine))) -eq $editorExe) { return $file }
    }
    # Blueprint-only hosts can have precompiled plugins without a project target receipt.
    $installed = Join-Path $engine 'Binaries\Win64\UnrealEditor.target'
    if ([IO.File]::Exists($installed)) { return $installed }
}

function Copy-ReceiptDependencies {
    $receipt = Find-EditorReceipt
    if (!$receipt) { return }
    $metadata = [IO.File]::ReadAllText($receipt) | ConvertFrom-Json
    if (IsWithin $receipt $root) { Copy-One $receipt (Join-Path $kit ('Binaries\Win64\' + [IO.Path]::GetFileName($receipt))) }
    foreach ($item in $metadata.RuntimeDependencies) {
        if (!$item.Path -or $item.Type -eq 'DebugNonUFS') { continue }
        $path = $item.Path.Replace('$(ProjectDir)', $root).Replace('$(EngineDir)', $engine)
        if (![IO.Path]::IsPathRooted($path)) { continue }
        $path = FullPath $path
        $relative = $null
        if (IsWithin $path $root) {
            $relative = $path.Substring($root.Length + 1)
            if (IsStageExcluded $relative) { continue }
        }
        # Installed/external plugins can be relocated under the staged project's Plugins.
        foreach ($pluginRoot in $relocatedRoots) {
            if (IsWithin $path $pluginRoot) {
                $relative = Join-Path $pluginDestinations[$pluginRoot] $path.Substring($pluginRoot.Length + 1)
                break
            }
        }
        if (!$relative -or (IsStageExcluded $relative) -or (IsEditorAsset $path) -or (IsContainer $path)) { continue }
        $omitted = $false
        foreach ($source in $excludedSources) {
            if (IsWithin $path $source) { $omitted = $true; break }
        }
        if ($omitted) { continue }
        if ($path -match '\.(pdb|ipdb|iobj|exp|ilk|lib|target|modules)$|\.patch_\d+\.(exe|dll)$') { continue }
        $target = Join-Path $kit $relative
        if ([IO.File]::Exists($target)) { continue }
        if (![IO.File]::Exists($path)) { throw "Missing editor runtime dependency from $receipt : $path" }
        Copy-One $path $target
    }
}

function Copy-Project {
    foreach ($name in $projectFolders) {
        Copy-Tree (Join-Path $root $name) (Join-Path $kit $name)
    }
    Copy-Tree (Join-Path $root 'Source\ThirdParty') (Join-Path $kit 'Source\ThirdParty')
    # The existing Package Mod command looks up the released asset registry by release/platform.
    $releases = Join-Path $root 'Releases'
    if ([IO.Directory]::Exists($releases)) {
        Get-StageTreeFiles $releases | ForEach-Object {
            if (!(IsContainer $_)) { Copy-One $_ (Join-Path $kit $_.Substring($root.Length + 1)) }
        }
    }
    foreach ($plugin in $pluginsToPackage) { Copy-Plugin $plugin }
    Copy-EditorModules $root $kit $settings.modules
    Copy-ReceiptDependencies
    $descriptor = [IO.File]::ReadAllText($project) | ConvertFrom-Json
    $descriptor.PSObject.Properties.Remove('AdditionalPluginDirectories')
    if ($descriptor.Plugins -and $excludedPlugins.Count) {
        $descriptor.Plugins = @($descriptor.Plugins | Where-Object { !$excludedPlugins.ContainsKey($_.Name) })
    }
    $manager = @($descriptor.Plugins | Where-Object { $_.Name -eq 'ModManager' })
    if ($manager.Count) { $manager[0].Enabled = $true }
    else {
        $plugins = @($descriptor.Plugins | Where-Object { $_ }) + @([pscustomobject]@{Name='ModManager'; Enabled=$true})
        $descriptor | Add-Member -Force NoteProperty Plugins $plugins
    }
    $descriptor | Add-Member -Force NoteProperty EngineAssociation "$($version.MajorVersion).$($version.MinorVersion)"
    # Preserve the original project and module names. UE resolves /Script references by module name.
    [IO.File]::WriteAllText((Join-Path $kit ([IO.Path]::GetFileName($project))), ($descriptor | ConvertTo-Json -Depth 100), $utf8)
}

$settings = [IO.File]::ReadAllText((FullPath $Request)) | ConvertFrom-Json
$project = FullPath $settings.project
$root = [IO.Path]::GetDirectoryName($project)
$engine = FullPath $settings.engine
$output = FullPath $settings.output
$projectName = [IO.Path]::GetFileNameWithoutExtension($project)
$tool = Join-Path $engine 'Binaries\Win64\UnrealPak.exe'
$finalName = if ($settings.stage) { "$projectName-ModKit" } else { "$projectName-EditorAssets.pak" }
$final = Join-Path $output $finalName
if (!(Test-Path -LiteralPath $tool -PathType Leaf)) { throw "UnrealPak is missing: $tool" }
if ($settings.stage -and (Test-Path -LiteralPath $final)) { throw "Stage destination already exists: $final. Choose a new parent folder." }
$projectFolders = @('Config','Platforms','Shaders','Resources','ThirdParty')
if ($settings.stage) {
    foreach ($folder in ($projectFolders + @('Content','Binaries','Plugins','Mods','Releases','Source'))) {
        if (IsWithin $output (Join-Path $root $folder)) { throw "Choose a Stage output outside the source $folder directory." }
    }
}
$content = Join-Path $root 'Content'
$catalog = @{}
$excludedPlugins = @{}
$excludedSources = @()
$pluginDestinations = @{}
$pluginsToPackage = @(
    foreach ($plugin in $settings.plugins) {
        $src = FullPath $plugin.source
        if ($settings.stage -and ((IsStageExcluded ($plugin.relative + '/')) -or
            ((IsWithin $src $root) -and (IsStageExcluded ($src.Substring($root.Length) + '/'))))) {
            $excludedPlugins[$plugin.name] = $true
            $excludedSources += $src
            continue
        }
        $plugin
    }
)
foreach ($plugin in $pluginsToPackage) {
    foreach ($required in $plugin.requiredPlugins) {
        if ($excludedPlugins.ContainsKey($required)) { throw "Cannot stage $($plugin.name): required editor plugin $required is in a blacklisted directory." }
    }
    $src = FullPath $plugin.source
    if ($settings.stage -and (IsWithin $final $src)) { throw "Stage destination is inside a source plugin: $src" }
    $target = FullPath (Join-Path $final $plugin.relative)
    if (!(IsWithin $target $final) -or $target -eq $final -or $catalog.ContainsKey($target)) { throw "Duplicate or invalid plugin destination: $target" }
    $catalog[$target] = $true
    if ($settings.stage -and $src -ne (FullPath (Join-Path $root $plugin.relative))) {
        $pluginDestinations[$src] = $plugin.relative
    }
}
$relocatedRoots = @($pluginDestinations.Keys | Sort-Object Length -Descending)
[void][IO.Directory]::CreateDirectory($output)
$scratch = Join-Path $output ('.modkit-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($scratch)
try {
    $kit = Join-Path $scratch 'Project'
    $pak = Join-Path $scratch "$projectName-EditorAssets.pak"
    if ($settings.stage) {
        $version = [IO.File]::ReadAllText((Join-Path $engine 'Build\Build.version')) | ConvertFrom-Json
        $engineBuildId = ([IO.File]::ReadAllText((Join-Path $engine 'Binaries\Win64\UnrealEditor.modules')) | ConvertFrom-Json).BuildId
        $pak = Join-Path $kit "Content\ModKit\$projectName-EditorAssets.pak"
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($pak))
    }
    $marker = Join-Path $scratch 'ModKit.version'
    [IO.File]::WriteAllText($marker, '1', $utf8)
    $response = Join-Path $scratch 'files.txt'
    $counts = @{files=0}
    $writer = New-Object IO.StreamWriter($response, $false, $utf8)
    try {
        # Anchor the index at the project root even if there is only one Content subfolder.
        $writer.WriteLine(('"{0}" "../../../ModKitProject/ModKit.version"' -f $marker))
        Write-ContentEntries $content 'Content'
        foreach ($plugin in $pluginsToPackage) {
            Write-ContentEntries (Join-Path (FullPath $plugin.source) 'Content') ($plugin.relative + '/Content')
        }
    } finally { $writer.Dispose() }
    $createArgs = @($pak, "-Create=$response")
    if ($settings.rehydrate) { $createArgs = @($project) + $createArgs }
    Invoke-Pak $createArgs
    Invoke-Pak @($pak, '-Test')
    # UnrealPak can skip a missing/unreadable source with a warning and still exit zero.
    $listing = Join-Path $scratch 'index.csv'
    Invoke-Pak @($pak, '-List', "-csv=$listing")
    $entries = [Linq.Enumerable]::Count([IO.File]::ReadLines($listing)) - 1
    if ($entries -ne ($counts.files + 1)) { throw "Incomplete Pak. Expected $($counts.files + 1) entries, found $entries." }
    if ($settings.stage) {
        Copy-Project
        [IO.Directory]::Move($kit, $final)
    } elseif ([IO.File]::Exists($final)) {
        [IO.File]::Replace($pak, $final, [System.Management.Automation.Language.NullString]::Value)
    } else {
        [IO.File]::Move($pak, $final)
    }
    Write-Output "Published $($counts.files) content files to $final"
} finally {
    if ([IO.Path]::GetDirectoryName((FullPath $scratch)) -eq $output -and [IO.Path]::GetFileName($scratch) -match '^\.modkit-[0-9a-f]{32}$') {
        [IO.Directory]::Delete($scratch, $true)
    }
}
