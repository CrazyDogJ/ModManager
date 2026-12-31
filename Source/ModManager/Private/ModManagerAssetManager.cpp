// Fill out your copyright notice in the Description page of Project Settings.


#include "ModManagerAssetManager.h"

#include "GameFeatureData.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/EngineVersionComparison.h"

void UModManagerAssetManager::ScanPrimaryAssetTypesFromConfig()
{
	Super::ScanPrimaryAssetTypesFromConfig();

	ScanPrimaryAssetTypesInPlugins();
}

void UModManagerAssetManager::ScanPrimaryAssetTypesInPlugins()
{
	const auto& PluginManager = IPluginManager::Get();
	const auto ContentPlugins = PluginManager.GetEnabledPluginsWithContent();
	TArray<FString> Paths;
	for (const auto Itr : ContentPlugins)
	{
		Paths.Add("/" + Itr->GetName());
	}
	
	const FPrimaryAssetType Type(TEXT("GameFeatureData"));
#if UE_VERSION_OLDER_THAN(5, 9, 0)
	ScanPathsForPrimaryAssets(Type, Paths, UGameFeatureData::StaticClass(), false, false);
#else
	const FPrimaryAssetTypeInfo TypeInfo(Type, UGameFeatureData::StaticClass(), false, false);
	ScanPathsForPrimaryAssets(Type, Paths, &TypeInfo);
#endif
}
