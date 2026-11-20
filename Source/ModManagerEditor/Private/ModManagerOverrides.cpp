// Copyright Epic Games, Inc. All Rights Reserved.

#include "ModManagerPackager.h"

#if ENGINE_MAJOR_VERSION == 5
#include "AssetRegistry/AssetData.h"
#include "AssetToolsModule.h"
#include "ContentBrowserModule.h"
#include "FileHelpers.h"
#include "IAssetTypeActions.h"
#include "IContentBrowserSingleton.h"
#include "Interfaces/IPluginManager.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"

#if defined(UE_IS_COOKED_EDITOR) && UE_IS_COOKED_EDITOR && __has_include("ModKitAssetPolicy.h")
#include "ModKitAssetPolicy.h"
#define MODMANAGER_COPY_WITH_KIT 1
#else
#define MODMANAGER_COPY_WITH_KIT 0
#endif

#define LOCTEXT_NAMESPACE "ModManagerOverrides"

namespace
{
const TCHAR* SectionName = TEXT("PluginSettings");
const TCHAR* RemapKey = TEXT("RemapPluginContentToGame");

FString PluginConfig(const IPlugin& Plugin)
{
	return Plugin.GetBaseDir() / TEXT("Config") / (TEXT("Default") + Plugin.GetName() + TEXT(".ini"));
}

bool IsGameAsset(const FAssetData& Asset)
{
	const FString Package = Asset.PackageName.ToString();
#if MODMANAGER_COPY_WITH_KIT
	if (UE::ModKit::IsBlocked(Package)) return false;
#endif
	return Package.StartsWith(TEXT("/Game/")) && Asset.AssetName == FPackageName::GetShortFName(Asset.PackageName)
		&& !Asset.IsRedirector() && !Asset.HasAnyPackageFlags(PKG_Cooked | PKG_FilterEditorOnly);
}

bool EnableRemapping(const IPlugin& Plugin)
{
	if (FModManagerPackager::IsGameOverrideMod(Plugin)) return true;
	const FText Prompt = FText::Format(LOCTEXT("Confirm", "Use {0} as a game override mod? Every package in this plugin will also be available at the matching /Game path when packaged with IoStore. Existing /Game packages at those paths will be replaced at load time."), FText::FromString(Plugin.GetName()));
	if (FMessageDialog::Open(EAppMsgType::YesNo, Prompt) != EAppReturnType::Yes) return false;

	const FString Filename = PluginConfig(Plugin);
	FConfigFile Config;
	Config.SetBool(SectionName, RemapKey, true);
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true) ||
		!Config.UpdateSinglePropertyInSection(*Filename, RemapKey, SectionName))
	{
		FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("ConfigError", "Could not enable game overrides in {0}."), FText::FromString(Filename)));
		return false;
	}
	return true;
}

void CopyOverrides(TSharedRef<IPlugin> Plugin, const TArray<FAssetData>& Assets)
{
	TArray<UObject*> Copies;
	TArray<UPackage*> Packages;
	TArray<FString> Skipped;
	bool bConfigured = false;
	IAssetTools& Tools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	for (const FAssetData& Asset : Assets)
	{
		const FString Package = Asset.PackageName.ToString();
		const FString Target = Plugin->GetMountedAssetPath() + Package.Mid(6);
		if (!IsGameAsset(Asset) || FPackageName::DoesPackageExist(Target) || FindPackage(nullptr, *Target))
		{
			Skipped.Add(Package);
			continue;
		}
#if MODMANAGER_COPY_WITH_KIT
		if (UE::ModKit::IsEnabled() && !UE::ModKit::CanWrite(Target))
		{
			Skipped.Add(Target);
			continue;
		}
#endif
		UObject* Source = Asset.GetAsset();
		const auto Actions = Source ? Tools.GetAssetTypeActionsForClass(Source->GetClass()).Pin() : nullptr;
		if (!Source || (Actions && !Actions->CanDuplicate(Asset, nullptr)))
		{
			Skipped.Add(Package);
			continue;
		}
		if (!bConfigured && !EnableRemapping(*Plugin)) return;
		bConfigured = true;
		UObject* Copy = Tools.DuplicateAsset(Asset.AssetName.ToString(), FPackageName::GetLongPackagePath(Target), Source);
		if (Copy)
		{
			Copies.Add(Copy);
			Packages.Add(Copy->GetOutermost());
		}
		else
		{
			Skipped.Add(Package);
		}
	}
	if (Copies.Num())
	{
		if (!UEditorLoadingAndSavingUtils::SavePackages(Packages, true))
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("SaveError", "Some copies could not be saved. Save them before packaging."));
		if (FSlateApplication::IsInitialized())
		{
			FModuleManager::LoadModuleChecked<FContentBrowserModule>("ContentBrowser").Get().SyncBrowserToAssets(Copies);
		}
	}
	if (Skipped.Num())
	{
		FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("Skipped", "Skipped existing destinations or assets that could not be duplicated:\n{0}"), FText::FromString(FString::Join(Skipped, TEXT("\n")))));
	}
}
}

bool FModManagerPackager::IsGameOverrideMod(const IPlugin& Plugin)
{
	FConfigFile Config;
	Config.Read(PluginConfig(Plugin));
	bool bRemap = false;
	Config.GetBool(SectionName, RemapKey, bRemap);
	return bRemap;
}

TSharedRef<FExtender> FModManagerPackager::ExtendAssetMenu(const TArray<FAssetData>& Assets)
{
	auto Extender = MakeShared<FExtender>();
	if (Assets.IsEmpty() || !Assets.ContainsByPredicate(IsGameAsset)) return Extender;
	TArray<TSharedRef<IPlugin>> Plugins;
	FindAvailableGameMods(Plugins, true);
	Plugins.RemoveAll([](const TSharedRef<IPlugin>& P)
	{
		return !P->CanContainContent() || !FPackageName::MountPointExists(P->GetMountedAssetPath());
	});
	Extender->AddMenuExtension("GetAssetActions", EExtensionHook::After, nullptr,
		FMenuExtensionDelegate::CreateLambda([Assets, Plugins](FMenuBuilder& Menu)
	{
		Menu.AddSubMenu(LOCTEXT("Copy", "Copy to Game Override Mod"), LOCTEXT("Hint", "Keep the /Game folder structure and asset name in the selected mod."),
			FNewMenuDelegate::CreateLambda([Assets, Plugins](FMenuBuilder& Sub)
		{
			if (Plugins.IsEmpty())
				Sub.AddMenuEntry(LOCTEXT("Empty", "No mounted content mod available"), FText::GetEmpty(), FSlateIcon(), FUIAction(FExecuteAction(), FCanExecuteAction::CreateLambda([] { return false; })));
			for (const auto& Plugin : Plugins)
			{
				Sub.AddMenuEntry(FText::FromString(Plugin->GetName()), FText::FromString(Plugin->GetMountedAssetPath()), FSlateIcon(),
					FUIAction(FExecuteAction::CreateLambda([Plugin, Assets] { CopyOverrides(Plugin, Assets); })));
			}
		}));
	}));
	return Extender;
}

#undef LOCTEXT_NAMESPACE
#endif
