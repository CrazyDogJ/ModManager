// Fill out your copyright notice in the Description page of Project Settings.


#include "ModManagerPackager.h"
#if defined(UE_IS_COOKED_EDITOR) && UE_IS_COOKED_EDITOR && __has_include("ModKitAssetPolicy.h")
#define MODMANAGER_WITH_KIT 1
#include "ModKitAssetPolicy.h"
#include "Async/Async.h"
#include "HAL/PlatformProcess.h"
#else
#define MODMANAGER_WITH_KIT 0
#endif

#include "DesktopPlatformModule.h"
#include "Misc/Guid.h"
#include "Misc/ScopeExit.h"
#include "Misc/FileHelper.h"
#include "FileHelpers.h"
#include "Interfaces/IPluginManager.h"
#include "IDesktopPlatform.h"
#include "IUATHelperModule.h"
#include "JsonObjectConverter.h"
#include "ModManagerEditor.h"
#include "ModManagerEditorCommands.h"
#include "ProjectDescriptor.h"
#include "SModPackagerDialog.h"
#include "Interfaces/IMainFrameModule.h"
#include "Interfaces/IProjectManager.h"
#if ENGINE_MAJOR_VERSION == 4
#include "ModManagerLibrary.h"
#endif
#include "ModPackagerSettingsProxy.h"
#include "Misc/LocalTimestampDirectoryVisitor.h"

#define LOCTEXT_NAMESPACE "ModManagerPackager"

DEFINE_LOG_CATEGORY(ModManagerPackager);

FModManagerPackager::FModManagerPackager()
{
}

FModManagerPackager::~FModManagerPackager()
{
}

void FModManagerPackager::OpenPluginPackager(TSharedRef<IPlugin> Plugin)
{
	IDesktopPlatform* DesktopPlatform = FDesktopPlatformModule::Get();

	FString DefaultDirectory = FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir());
	FString OutputDirectory;

	// Prompt the user to save all dirty packages. We'll ensure that if any packages from the mod that the user wants to
	// package are dirty that they will not be able to save them.

	if (!IsAllContentSaved(Plugin))
	{
		FEditorFileUtils::SaveDirtyPackages(true, true, true);
	}

	if (IsAllContentSaved(Plugin))
	{
		void* ParentWindowWindowHandle = nullptr;
		IMainFrameModule& MainFrameModule = FModuleManager::LoadModuleChecked<IMainFrameModule>(TEXT("MainFrame"));
		const TSharedPtr<SWindow>& MainFrameParentWindow = MainFrameModule.GetParentWindow();
		if (MainFrameParentWindow.IsValid() && MainFrameParentWindow->GetNativeWindow().IsValid())
		{
			ParentWindowWindowHandle = MainFrameParentWindow->GetNativeWindow()->GetOSWindowHandle();
		}

		auto NewInfo = MakeModInfoFromPlugin(Plugin);
		
		ETargetPlatform TargetPlatform;
		if (ShowModSettingsWindow(NewInfo, TargetPlatform))
		{
			if (DesktopPlatform->OpenDirectoryDialog(ParentWindowWindowHandle, LOCTEXT("SelectOutputFolderTitle", "Select mod output directory:").ToString(), DefaultDirectory, OutputDirectory))
			{
				PackagePlugin(Plugin, OutputDirectory, NewInfo, TargetPlatform);
			}
		}
	}
	else
	{
		FText PackageModError = FText::Format(LOCTEXT("PackageModError_UnsavedContent", "You must save all assets in {0} before you can share it."), FText::FromString(Plugin->GetName()));

		FMessageDialog::Open(EAppMsgType::Ok, PackageModError);
	}
}

bool FModManagerPackager::ShowModSettingsWindow(FModInfo& OutSettings, ETargetPlatform& OutTargetPlatform)
{
	UModPackagerSettingsProxy* Proxy = NewObject<UModPackagerSettingsProxy>();
	Proxy->Settings = OutSettings;
	Proxy->AddToRoot(); // 防止垃圾回收
 
	TSharedRef<SWindow> ModalWindow = SNew(SWindow)
		.Title(FText::FromString("Mod Settings"))
		.ClientSize(FVector2D(500, 500))
		.SupportsMaximize(false)
		.SupportsMinimize(false);
 
	TSharedRef<SModPackagerDialog> DialogWidget = SNew(SModPackagerDialog)
		.SettingsProxy(Proxy)
		.ParentWindow(ModalWindow);
 
	ModalWindow->SetContent(DialogWidget);
 
	// 关键：以模态形式添加窗口
	GEditor->EditorAddModalWindow(ModalWindow);
 
	bool bSuccess = false;
	if (DialogWidget->bUserConfirmed)
	{
		OutSettings = Proxy->Settings;
		OutTargetPlatform = Proxy->TargetPlatform;
		bSuccess = true;
	}
 
	Proxy->RemoveFromRoot();
	return bSuccess;
}

bool FModManagerPackager::IsAllContentSaved(TSharedRef<IPlugin> Plugin)
{
	TArray<UPackage*> UnsavedPackages;
	FEditorFileUtils::GetDirtyContentPackages(UnsavedPackages);
	FEditorFileUtils::GetDirtyWorldPackages(UnsavedPackages);
	const FString Root = Plugin->GetMountedAssetPath();
	return !UnsavedPackages.ContainsByPredicate([&](const UPackage* Package) { return Package->GetName().StartsWith(Root); });
}

void FModManagerPackager::PackagePlugin(TSharedRef<class IPlugin> Plugin, const FString& OutputDirectory, const FModInfo& InModInfo, const ETargetPlatform& TargetPlatform)
{
#if MODMANAGER_WITH_KIT
	if (UE::ModKit::IsEnabled())
	{
		if (TargetPlatform != ETargetPlatform::Win64 || UE::ModKit::ActiveMount() != Plugin->GetMountedAssetPath())
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("KitInvalidTarget", "Choose Win64 and the mod selected at editor startup."));
			return;
		}
		const FString Script = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Build/ModKit/PackageMod.ps1"));
		const FString TempDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ModKit/Requests"));
		const FString Request = TempDir / (FGuid::NewGuid().ToString() + TEXT(".json"));
		FString Json;
		if (!IFileManager::Get().MakeDirectory(*TempDir, true) ||
			!FJsonObjectConverter::UStructToJsonObjectString<FModInfo>(InModInfo, Json) ||
			!FFileHelper::SaveStringToFile(Json, *Request, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("KitRequestFailed", "Could not create the packaging request."));
			return;
		}
		const FString Args = FString::Printf(TEXT("-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"%s\" -Mod \"%s\" -Output \"%s\" -Info \"%s\" -InfoName \"%s\""),
			*Script, *Plugin->GetName(), *OutputDirectory, *Request, *UModManagerLibrary::GetModInfoFileName());
		Async(EAsyncExecution::Thread, [Args, Request]()
		{
			int32 Code = -1;
			FString StdOut, StdErr;
			const bool bLaunched = FPlatformProcess::ExecProcess(TEXT("powershell.exe"), *Args, &Code, &StdOut, &StdErr);
			IFileManager::Get().Delete(*Request);
			AsyncTask(ENamedThreads::GameThread, [bOk = bLaunched && Code == 0, Output = MoveTemp(StdOut), Error = MoveTemp(StdErr)]()
			{
				UE_LOG(ModManagerPackager, Display, TEXT("%s\n%s"), *Output, *Error);
				FMessageDialog::Open(EAppMsgType::Ok, bOk ? LOCTEXT("KitSuccess", "Mod packaged successfully.") :
					LOCTEXT("KitFailed", "Mod packaging failed. See the Output Log for the cooker or container error."));
			});
		});
		return;
	}
#endif
#if PLATFORM_WINDOWS
	FText PlatformName = LOCTEXT("PlatformName_Windows", "Win64");
#elif PLATFORM_MAC
	FText PlatformName = LOCTEXT("PlatformName_Mac", "Mac");
#elif PLATFORM_LINUX
	FText PlatformName = LOCTEXT("PlatformName_Linux", "Linux");
#else
	FText PlatformName = LOCTEXT("PlatformName_Desktop", "Desktop");
#endif

	FString ReleaseVersion;
	FString GameModuleName;

	FString ProjectDir = FPaths::GetPath(FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()));
	FString ReleasesDir = FString::Printf(TEXT("%s/Releases"), *ProjectDir);

	// look for any AssetRegistry.bin files to find the release directory to base this packaging on
	TArray<FString> AssetRegistries = GetAllFilesInDirectory(ReleasesDir, true, TEXT("AssetRegistry"), TEXT(""));
	if( AssetRegistries.Num() < 1 )
	{
		UE_LOG(ModManagerPackager, Error, TEXT("Failed to find an AssetRegistry to determine the release data to use!  Make sure you propeerly set up [ProjectDir]/Releases as described in the documentation."));
		return;
	}

	// fetch first dir name under the Releases dir from the first AssetRegistry found, to determine the release data to use for this packaging
	TArray<FString> AssetRegistryPathSegments;
	AssetRegistries[0].Replace(*ReleasesDir, TEXT("")).TrimChar(*TEXT("/")).ParseIntoArray(AssetRegistryPathSegments, TEXT("/"));
	ReleaseVersion = AssetRegistryPathSegments[0];
	UE_LOG(ModManagerPackager, Display, TEXT("***** Basing mod packaging on release: %s *****"), *ReleaseVersion);

	// determine the game module, the mods are packaged for - VERY simple implementation, this only works if you have ONE module (or the first one is the right one)
	const FProjectDescriptor* Project = IProjectManager::Get().GetCurrentProject();

	if( Project->Modules.Num() > 1 )
	{
		UE_LOG(ModManagerPackager, Warning, TEXT("There are more than one modules in this project, you might want to doublecheck if we're using the right one!"));
	}

	if (Project->Modules.IsValidIndex(0))
	{
		GameModuleName = Project->Modules[0].Name.ToString();
		UE_LOG(ModManagerPackager, Display, TEXT("***** Determined game module name mods are supposingly packaged for: %s *****"), *GameModuleName);
	}
	else
	{
		UE_LOG(ModManagerPackager, Display, TEXT("***** Project has no module. *****"));
	}

	// set up some path names where things are going
	const FString StagePath = OutputDirectory / (TEXT(".ModManager-") + FGuid::NewGuid().ToString());

	const auto PluginName = Plugin->GetName();
	
	// Target platform string.
	FString TargetPlatformString;
	switch (TargetPlatform)
	{
	case ETargetPlatform::Win64: TargetPlatformString = TEXT("Win64");
		break;
	case ETargetPlatform::Win32: TargetPlatformString = TEXT("Win32");
		break;
	case ETargetPlatform::Mac: TargetPlatformString = TEXT("Mac");
		break;
	case ETargetPlatform::Linux: TargetPlatformString = TEXT("Linux");
		break;
	}
	
	// UAT command for packaging our mod
	FString CommandLine = FString::Printf(TEXT(
		"BuildCookRun"
		// Project Name
		" -project=\"%s\""
		// Mod Name
		" -dlcname=\"%s\""
		// Version based (AssetRegistry.bin)
		" -basedonreleaseversion=\"%s\""
		// Archive path
		" -archive"
		" -archivedirectory=\"%s\""
		// Target platform
		" -platform=\"%s\""
		// Include engine content if something missing.(Would be trigger some issues when multiple mods reference to engine assets!!!)
		" -DLCIncludeEngineContent"
		// Include plugin description file to read in release game.
		" -DLCPakPluginFile"
		// No debug info to stage and Perforce
		" -nodebuginfo"
		" -noP4"
		// UAT should be compiled already
		" -nocompile -nocompileeditor"
		// No cook all, just cook delta. pak will compressed and for distribution.
		" -cook -stage -package -pak -compressed -distribution"
		// Avoid stuck and log code error, used for editor tools.
		" -unattended -utf8output"
		// Should be shipping for mods. If you need server, you should modify here( Since we are using shipping engine, so we have no server needed. )
		// " -server"
		" -clientconfig=Shipping -serverconfig=Shipping"),
	                                      *FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()),
	                                      *PluginName,
	                                      *ReleaseVersion,
	                                      *StagePath,
	                                      *TargetPlatformString
	);

#if ENGINE_MAJOR_VERSION == 5
	if (InModInfo.bOverrideGameContent)
	{
		// The native DLC remap expects every cooked package to belong to this plugin.
		CommandLine += FString::Printf(TEXT(" -iostore -AdditionalCookerOptions=\"-DlcPluginOnly -EnablePlugins=%s\""), *PluginName);
	}
#endif
	FText PackagingText = FText::Format(LOCTEXT("ModManagerEditor_PackagePluginTaskName", "Packaging {0}"), FText::FromString(Plugin->GetName()));

	if (bPackaging)
	{
		FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("Busy", "Wait for the current mod package to finish."));
		return;
	}
	bPackaging = true;
	// Disable other plugins before create uat task.
	DisableOtherModPlugins(Plugin);
	
	// Disable encryto when packaging mods
	DisableEncryption();
	
	IUATHelperModule::Get().CreateUatTask(CommandLine, PlatformName, PackagingText,
	    PackagingText, FModManagerEditorStyle::Get().GetBrush(TEXT("ModManagerEditor.PackageModAction")), 
#if ENGINE_MAJOR_VERSION == 5
	    nullptr,
#else
#endif
	    // 修复：后台打包结束时仍需恢复配置，回调持有打包器直至还原完成。
	    [OutputDirectory, StagePath, Packager = AsShared(), PluginName, InModInfo]
		(FString TaskResult, double TimeSec)
	    {
			ON_SCOPE_EXIT
			{
				Packager->EnableLastModPlugins();
				Packager->RestoreEncryptionSettings();
				Packager->bPackaging = false;
			};
			if (TaskResult != TEXT("Completed")) return;

			const TArray<FString> Files = UModManagerLibrary::GetAllPaksInPath(StagePath, true);
			const FString Destination = OutputDirectory / PluginName;
			auto& FileManager = IFileManager::Get();
			if (Files.Num() == 0 || !FileManager.MakeDirectory(*Destination, true))
			{
				UE_LOG(ModManagerPackager, Error, TEXT("Could not publish mod from %s to %s."), *StagePath, *Destination);
				return;
			}
			for (const FString& File : Files)
			{
				if (FileManager.Copy(*(Destination / FPaths::GetCleanFilename(File)), *File) != COPY_OK)
				{
					UE_LOG(ModManagerPackager, Error, TEXT("Could not publish %s. Archive retained at %s."), *File, *StagePath);
					return;
				}
			}

			FString Json;
			if (!FJsonObjectConverter::UStructToJsonObjectString<FModInfo>(InModInfo, Json) ||
				!FFileHelper::SaveStringToFile(Json, *(Destination / UModManagerLibrary::GetModInfoFileName())))
			{
				UE_LOG(ModManagerPackager, Error, TEXT("Could not publish mod metadata to %s."), *Destination);
				return;
			}
			FileManager.DeleteDirectory(*StagePath, false, true);
	    });
}

void FModManagerPackager::FindAvailableGameMods(TArray<TSharedRef<IPlugin>>& OutAvailableGameMods, bool bForOverrideCopy)
{
	OutAvailableGameMods.Empty();

	// Find available game mods from the list of discovered plugins

	for (TSharedRef<IPlugin> Plugin : IPluginManager::Get().GetDiscoveredPlugins())
	{
#if MODMANAGER_WITH_KIT
		if (UE::ModKit::IsEnabled() && Plugin->GetMountedAssetPath() != UE::ModKit::ActiveMount()) continue;
#endif
		if (Plugin->GetLoadedFrom() != EPluginLoadedFrom::Project) continue;
		bool bAvailable = Plugin->GetType() == EPluginType::Mod || Plugin->GetDescriptorFileName().Contains(TEXT("/GameFeatures/"));
#if ENGINE_MAJOR_VERSION == 5
		if (!bAvailable && Plugin->CanContainContent() && Plugin->GetDescriptor().Modules.Num() == 0)
		{
			// An ordinary content plugin joins the packaging menu after its author opts in.
			bAvailable = bForOverrideCopy || IsGameOverrideMod(*Plugin);
		}
#endif
		if (bAvailable) OutAvailableGameMods.Add(Plugin);
	}
}

void FModManagerPackager::GeneratePackagerMenuContent_Internal(class FMenuBuilder& MenuBuilder, const TArray<TSharedPtr<FUICommandInfo>>& Commands)
{
	for (TSharedPtr<FUICommandInfo> Command : Commands)
	{
		MenuBuilder.AddMenuEntry(Command, NAME_None, TAttribute<FText>(), TAttribute<FText>(), FSlateIcon(FModManagerEditorStyle::GetStyleSetName(), "ModManagerEditor.Folder"));
	}
}

void FModManagerPackager::GeneratePackagerMenuContent(class FMenuBuilder& MenuBuilder)
{
	TArray<TSharedRef<IPlugin>> AvailableGameMods;
	FindAvailableGameMods(AvailableGameMods);
	GetAvailableModCommands(AvailableGameMods);

	// Regenerate the action list
	TSharedPtr<FUICommandList> GameModActionsList = MakeShareable(new FUICommandList);

	for (int32 Index = 0; Index < ModCommands.Num(); ++Index)
	{
		GameModActionsList->MapAction(
			ModCommands[Index],
			// 修复：菜单可能比打包器活得更久，使用弱共享绑定。
			FExecuteAction::CreateSP(this, &FModManagerPackager::OpenPluginPackager, AvailableGameMods[Index]),
			FCanExecuteAction()
		);
	}

	TArray<TSharedPtr<FUICommandInfo>> Commands;

	MenuBuilder.PushCommandList(GameModActionsList.ToSharedRef());
	GeneratePackagerMenuContent_Internal(MenuBuilder, ModCommands);
	MenuBuilder.PopCommandList();
}

TSharedRef<SWidget> FModManagerPackager::GeneratePackagerComboButtonContent()
{
	// Regenerate the game mod commands
	TArray<TSharedRef<IPlugin>> AvailableGameMods;
	FindAvailableGameMods(AvailableGameMods);

	GetAvailableModCommands(AvailableGameMods);

	// Regenerate the action list
	TSharedPtr<FUICommandList> GameModActionsList = MakeShareable(new FUICommandList);

	for (int32 Index = 0; Index < ModCommands.Num(); ++Index)
	{
		GameModActionsList->MapAction(
			ModCommands[Index],
			// 修复：菜单可能比打包器活得更久，使用弱共享绑定。
			FExecuteAction::CreateSP(this, &FModManagerPackager::OpenPluginPackager, AvailableGameMods[Index]),
			FCanExecuteAction()
		);
	}

	// Show the drop down menu
	const bool bShouldCloseWindowAfterMenuSelection = true;
	FMenuBuilder MenuBuilder(bShouldCloseWindowAfterMenuSelection, GameModActionsList);

	MenuBuilder.BeginSection(NAME_None, LOCTEXT("PackageMod", "Share..."));
	{
		GeneratePackagerMenuContent_Internal(MenuBuilder, ModCommands);
	}
	MenuBuilder.EndSection();

	return MenuBuilder.MakeWidget();
}

void FModManagerPackager::GetAvailableModCommands(const TArray<TSharedRef<IPlugin>>& AvailableMod)
{
	if (ModCommands.Num() > 0)
	{
		// Unregister UI Commands
		FModManagerEditorCommands::Get().UnregisterModCommands(ModCommands);
	}
	ModCommands.Empty(AvailableMod.Num());

	ModCommands = FModManagerEditorCommands::Get().RegisterModCommands(AvailableMod);
}

TArray<FString> FModManagerPackager::GetAllFilesInDirectory(const FString Directory, const bool FullPath, const FString OnlyFilesStartingWith, const FString OnlyFilesWithExtension)
{
	// Get all files in directory
	TArray<FString> DirectoriesToSkip;
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	FLocalTimestampDirectoryVisitor Visitor(PlatformFile, DirectoriesToSkip, DirectoriesToSkip, false);
	PlatformFile.IterateDirectory(*Directory, Visitor);
	TArray<FString> Files;

	for (TMap<FString, FDateTime>::TIterator TimestampIt(Visitor.FileTimes); TimestampIt; ++TimestampIt)
	{
		const FString FilePath = TimestampIt.Key();
		const FString FileName = FPaths::GetCleanFilename(FilePath);
		bool ShouldAddFile = true;

		// Check if filename starts with required characters
		if (!OnlyFilesStartingWith.IsEmpty())
		{
			const FString left = FileName.Left(OnlyFilesStartingWith.Len());

			if (!(FileName.Left(OnlyFilesStartingWith.Len()).Equals(OnlyFilesStartingWith, ESearchCase::IgnoreCase)))
			{
				ShouldAddFile = false;
			}
		}

		// Check if file extension is required characters
		if (!OnlyFilesWithExtension.IsEmpty())
		{
			if (!(FPaths::GetExtension(FileName, false).Equals(OnlyFilesWithExtension, ESearchCase::IgnoreCase)))
			{
				ShouldAddFile = false;
			}
		}

		// Add full path to results
		if (ShouldAddFile)
		{
			Files.Add(FullPath ? FilePath : FileName);
		}
	}

	return Files;
}

void FModManagerPackager::DisableOtherModPlugins(TSharedRef<IPlugin> ExcludePlugin)
{
	DisabledModPlugins.Empty();
	
	for (TSharedRef<IPlugin> Plugin : IPluginManager::Get().GetDiscoveredPlugins())
	{
		if (Plugin->GetLoadedFrom() == EPluginLoadedFrom::Project &&
			Plugin->GetType() == EPluginType::Mod &&
			Plugin != ExcludePlugin &&
			Plugin->IsEnabled())
		{
			DisabledModPlugins.Add(Plugin->GetName());
			FText OutResult;
			IProjectManager::Get().SetPluginEnabled(Plugin->GetName(), false, OutResult);
			// Try to save the project file if needed
			if (IProjectManager::Get().IsCurrentProjectDirty())
			{
				IProjectManager::Get().SaveCurrentProjectToDisk(OutResult);
			}
		}
	}
}

void FModManagerPackager::DisableEncryption()
{
	const auto DefaultCryptoKeysSettings = GetMutableDefault<UCryptoKeysSettings>();
	bEncryptPakIniFiles = DefaultCryptoKeysSettings->bEncryptPakIniFiles;
	bEncryptAllAssetFiles = DefaultCryptoKeysSettings->bEncryptAllAssetFiles;
	bEncryptPakIndex = DefaultCryptoKeysSettings->bEncryptPakIndex;
	bEncryptUAssetFiles = DefaultCryptoKeysSettings->bEncryptUAssetFiles;
	EncryptionString = DefaultCryptoKeysSettings->EncryptionKey;
	SecondaryEncryptionKeys = DefaultCryptoKeysSettings->SecondaryEncryptionKeys;
	DefaultCryptoKeysSettings->bEncryptAllAssetFiles = false;
	DefaultCryptoKeysSettings->bEncryptPakIndex = false;
	DefaultCryptoKeysSettings->bEncryptUAssetFiles = false;
	DefaultCryptoKeysSettings->bEncryptPakIniFiles = false;
	DefaultCryptoKeysSettings->EncryptionKey = FString();
	DefaultCryptoKeysSettings->SecondaryEncryptionKeys = {};
	DefaultCryptoKeysSettings->SaveConfig(CPF_Config, *GetConfigFilename(DefaultCryptoKeysSettings));
}

void FModManagerPackager::EnableLastModPlugins()
{
	for (auto Itr : DisabledModPlugins)
	{
		FText OutResult;
		IProjectManager::Get().SetPluginEnabled(Itr, true, OutResult);
		// Try to save the project file if needed
		if (IProjectManager::Get().IsCurrentProjectDirty())
		{
			IProjectManager::Get().SaveCurrentProjectToDisk(OutResult);
		}
	}

	DisabledModPlugins.Empty();
}

void FModManagerPackager::RestoreEncryptionSettings() const
{
	const auto DefaultCryptoKeysSettings = GetMutableDefault<UCryptoKeysSettings>();
	DefaultCryptoKeysSettings->bEncryptAllAssetFiles = bEncryptAllAssetFiles;
	DefaultCryptoKeysSettings->bEncryptPakIndex = bEncryptPakIndex;
	DefaultCryptoKeysSettings->bEncryptUAssetFiles = bEncryptUAssetFiles;
	DefaultCryptoKeysSettings->bEncryptPakIniFiles = bEncryptPakIniFiles;
	DefaultCryptoKeysSettings->EncryptionKey = EncryptionString;
	DefaultCryptoKeysSettings->SecondaryEncryptionKeys = SecondaryEncryptionKeys;
	DefaultCryptoKeysSettings->SaveConfig(CPF_Config, *GetConfigFilename(DefaultCryptoKeysSettings));
}

FModInfo FModManagerPackager::MakeModInfoFromPlugin(TSharedRef<IPlugin> Plugin)
{
	FModInfo ModInfo;
	
#if ENGINE_MAJOR_VERSION == 5
	ModInfo.bOverrideGameContent = IsGameOverrideMod(*Plugin);
#endif
	ModInfo.ModName = Plugin->GetName();
	ModInfo.Author = Plugin->GetDescriptor().CreatedBy;
	ModInfo.Description = Plugin->GetDescriptor().Description;
	ModInfo.Version = FString::Printf(TEXT("%d"), Plugin->GetDescriptor().Version);
	ModInfo.ModPluginName = Plugin->GetName();
	// Add dependencies.
	for (FPluginReferenceDescriptor Descriptor : Plugin->GetDescriptor().Plugins)
	{
		ModInfo.Dependencies.Add(Descriptor.Name);
	}
	
	FString PluginDirectory = FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir());
	const FString ProjectDirectory = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()) / TEXT("");
	if (FPaths::MakePathRelativeTo(PluginDirectory, *ProjectDirectory))
	{
		ModInfo.CustomRelativePath = PluginDirectory / TEXT("");
	}

	return ModInfo;
}

#undef LOCTEXT_NAMESPACE
