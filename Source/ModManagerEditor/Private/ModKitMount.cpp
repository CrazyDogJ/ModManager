#include "ModKitTools.h"
#include "CoreMinimal.h"

#if ENGINE_MAJOR_VERSION == 5
#include "AssetRegistry/AssetRegistryModule.h"
#include "HAL/PlatformFileManager.h"
#include "IPlatformFilePak.h"
#include "Misc/PackageName.h"
#include "ModManagerEditor.h"

namespace ModKit
{
static TArray<FString> PendingAssetFiles;

// UnrealPak stores the longest common directory. Preserve any subdirectory below
// Content (e.g. a Pak containing just one blueprint in Content/Weapons).
static bool ResolveRoot(const FString& Stored, const TArray<FString>& Entries, FString& Local)
{
    FString Relative = Stored;
    FPaths::NormalizeDirectoryName(Relative);
    if (Relative.RemoveFromStart(TEXT("../../../")))
    {
        const int32 Slash = Relative.Find(TEXT("/"));
        const FString Project = Slash == INDEX_NONE ? Relative : Relative.Left(Slash);
        if (Project.IsEmpty() || Project == TEXT("..") || Project == TEXT("Engine")) return false;
        Relative = Slash == INDEX_NONE ? FString() : Relative.Mid(Slash + 1);
    }
    for (const FString& Entry : Entries)
    {
        if (!Entry.StartsWith(Stored)) return false;
        const FString Name = Relative / Entry.Mid(Stored.Len());
        if (Name.Contains(TEXT(":")) || Name.StartsWith(TEXT("/")) || (TEXT("/") + Name + TEXT("/")).Contains(TEXT("/../"))) return false;
        if (Name == TEXT("ModKit.version") || Name.StartsWith(TEXT("Content/"))) continue;
        if ((Name.StartsWith(TEXT("Plugins/")) || Name.StartsWith(TEXT("Mods/"))) && Name.Contains(TEXT("/Content/"))) continue;
        return false;
    }
    Local = FPaths::CreateStandardFilename(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / Relative));
    FPaths::NormalizeDirectoryName(Local);
    Local += TEXT("/");
    return true;
}

void MountContentPaks()
{
    if (FPlatformProperties::RequiresCookedData()) return;
    IPlatformFile& Disk = IPlatformFile::GetPlatformPhysical();
    TArray<FString> Files;
    Disk.FindFilesRecursively(Files, *FPaths::ProjectContentDir(), TEXT(".pak"));
    Files.RemoveAll([&Disk](const FString& File) { return Disk.FileExists(*FPaths::ChangeExtension(File, TEXT("utoc"))); });
    if (Files.IsEmpty()) return;
    Files.Sort();

    FPlatformFileManager& Manager = FPlatformFileManager::Get();
    auto* Layer = static_cast<FPakPlatformFile*>(Manager.FindPlatformFile(FPakPlatformFile::GetTypeName()));
    if (!Layer)
    {
        // The PakFile module owns this singleton and removes it from the chain at shutdown.
        Layer = static_cast<FPakPlatformFile*>(Manager.GetPlatformFile(FPakPlatformFile::GetTypeName()));
        if (!Layer || !Layer->Initialize(&Manager.GetPlatformFile(), TEXT("-StartupPaksWildcard=*.modkit-unused")))
        {
            UE_LOG(LogModManagerEditor, Error, TEXT("Cannot initialize the PakFile layer for Mod Kit content."));
            return;
        }
        Manager.SetPlatformFile(*Layer);
        Layer->InitializeNewAsyncIO();
    }
    TArray<FString> Mounted;
    Layer->GetMountedPakFilenames(Mounted);
    for (const FString& File : Files)
    {
        TRefCountPtr<FPakFile> Index = new FPakFile(&Disk, *File, false);
        TArray<FString> Entries;
        if (Index->IsValid()) Index->GetPrunedFilenames(Entries);
        FString Root;
        if (Entries.IsEmpty() || !ResolveRoot(Index->GetMountPoint(), Entries, Root))
        {
            UE_LOG(LogModManagerEditor, Warning, TEXT("Skipping %s: expected a project Content Pak or a Mod Kit Pak."), *File);
            continue;
        }
        const FString Stored = Index->GetMountPoint();
        Index.SafeRelease();
        // With -UsePaks, UE may have already mounted Content/Paks using the producer's path.
        const FString* Existing = Mounted.FindByPredicate([&File](const FString& Name) { return FPaths::IsSamePath(File, Name); });
        bool bAlreadyAtRoot = false;
        if (Existing)
        {
            TArray<FString> ActiveEntries;
            Layer->GetPrunedFilenamesInPakFile(*Existing, ActiveEntries);
            bAlreadyAtRoot = !ActiveEntries.IsEmpty() && FPaths::IsSamePath(ActiveEntries[0], Root / Entries[0].Mid(Stored.Len()));
        }
        if (Existing && !bAlreadyAtRoot && !Layer->Unmount(**Existing))
        {
            UE_LOG(LogModManagerEditor, Error, TEXT("Cannot relocate already mounted Pak %s"), *File);
            continue;
        }
        if (!bAlreadyAtRoot && !Layer->Mount(*File, 0, *Root))
        {
            UE_LOG(LogModManagerEditor, Error, TEXT("Cannot mount %s at %s"), *File, *Root);
            continue;
        }
        for (FString& Entry : Entries)
        {
            if ((Entry.EndsWith(TEXT(".uasset")) || Entry.EndsWith(TEXT(".umap"))) && Entry.RemoveFromStart(Stored))
                PendingAssetFiles.Add(Root / Entry);
        }
        UE_LOG(LogModManagerEditor, Display, TEXT("Mod Kit mounted %s at %s (%d entries)"), *File, *Root, Entries.Num());
    }
}

void ScanMountedAssets()
{
    if (PendingAssetFiles.IsEmpty()) return;
    IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
    Registry.ScanFilesSynchronous(PendingAssetFiles, true);
    UE_LOG(LogModManagerEditor, Display, TEXT("Mod Kit scanned %d package files."), PendingAssetFiles.Num());
    PendingAssetFiles.Reset();
}
}
#endif
