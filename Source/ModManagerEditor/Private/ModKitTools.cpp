#include "ModKitTools.h"
#include "CoreMinimal.h"

#if ENGINE_MAJOR_VERSION == 5 && PLATFORM_WINDOWS
#include "Async/Async.h"
#include "DesktopPlatformModule.h"
#include "FileHelpers.h"
#include "Framework/Application/SlateApplication.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"
#include "Json.h"
#include "Misc/AsyncTaskNotification.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "ModManagerEditor.h"
#include "ProjectDescriptor.h"
#include "ToolMenus.h"
#if __has_include("Virtualization/VirtualizationSystem.h")
#include "Virtualization/VirtualizationSystem.h"
#endif

#define LOCTEXT_NAMESPACE "ModKitTools"
namespace ModKit
{
static TFuture<void> BuildTask;
static FDelegateHandle MenusHandle;

static FString BuildScript()
{
    return FPaths::ConvertRelativePathToFull(IPluginManager::Get().FindPlugin(TEXT("ModManager"))->GetBaseDir() / TEXT("Scripts/BuildModKit.ps1"));
}

static TArray<TSharedPtr<FJsonValue>> EditorModules(const TArray<FModuleDescriptor>& Modules)
{
    TArray<TSharedPtr<FJsonValue>> Names;
    for (const auto& Module : Modules)
        if (Module.IsCompiledInCurrentConfiguration())
            Names.Add(MakeShared<FJsonValueString>(Module.Name.ToString()));
    return Names;
}

static bool WriteRequest(const FString& File, bool bStage, const FString& Output)
{
    const FString Project = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
    const FString Root = FPaths::GetPath(Project) + TEXT("/");
    auto Request = MakeShared<FJsonObject>();
    Request->SetStringField(TEXT("project"), Project);
    Request->SetStringField(TEXT("engine"), FPaths::ConvertRelativePathToFull(FPaths::EngineDir()));
    Request->SetStringField(TEXT("output"), Output);
    Request->SetBoolField(TEXT("stage"), bStage);
    if (bStage)
    {
        FString DefaultEditorTarget;
        GConfig->GetString(TEXT("/Script/BuildSettings.BuildSettings"), TEXT("DefaultEditorTarget"), DefaultEditorTarget, GEngineIni);
        Request->SetStringField(TEXT("defaultEditorTarget"), DefaultEditorTarget);
    }
#if __has_include("Virtualization/VirtualizationSystem.h")
    using UE::Virtualization::IVirtualizationSystem;
    Request->SetBoolField(TEXT("rehydrate"), IVirtualizationSystem::IsInitialized() && IVirtualizationSystem::Get().IsEnabled());
#endif
    Request->SetArrayField(TEXT("modules"), EditorModules(IProjectManager::Get().GetCurrentProject()->Modules));
    TArray<TSharedPtr<FJsonValue>> Plugins;
    for (const auto& Plugin : IPluginManager::Get().GetDiscoveredPlugins())
    {
        FString Source = FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir());
        FPaths::NormalizeDirectoryName(Source);
        const bool bLocal = FPaths::IsUnderDirectory(Source, Root);
        const bool bExternal = Plugin->GetType() == EPluginType::External;
        const bool bMarketplace = FPaths::IsUnderDirectory(Source, FPaths::EnginePluginsDir() / TEXT("Marketplace"));
        if (!bLocal && !bExternal && Plugin->GetName() != TEXT("ModManager") && !(bMarketplace && Plugin->IsEnabled())) continue;
        FString Relative = Source;
        if (bLocal) FPaths::MakePathRelativeTo(Relative, *Root);
        if (!bLocal || !(Relative.StartsWith(TEXT("Plugins/")) || Relative.StartsWith(TEXT("Mods/"))))
            Relative = TEXT("Plugins/") + Plugin->GetName();
        auto Item = MakeShared<FJsonObject>();
        Item->SetStringField(TEXT("source"), Source);
        Item->SetStringField(TEXT("relative"), Relative);
        Item->SetStringField(TEXT("name"), Plugin->GetName());
        Item->SetArrayField(TEXT("modules"), Plugin->IsEnabled() ? EditorModules(Plugin->GetDescriptor().Modules) : TArray<TSharedPtr<FJsonValue>>());
        if (bStage && Plugin->IsEnabled())
        {
            TArray<TSharedPtr<FJsonValue>> Required;
            for (const FPluginReferenceDescriptor& Ref : Plugin->GetDescriptor().Plugins)
            {
                if (!Ref.bOptional && Ref.IsEnabledForPlatform(TEXT("Win64")) &&
                    Ref.IsEnabledForTarget(EBuildTargetType::Editor) && Ref.IsEnabledForTargetConfiguration(EBuildConfiguration::Development))
                {
                    Required.Add(MakeShared<FJsonValueString>(Ref.Name));
                }
            }
            Item->SetArrayField(TEXT("requiredPlugins"), Required);
        }
        Plugins.Add(MakeShared<FJsonValueObject>(Item));
    }
    Request->SetArrayField(TEXT("plugins"), Plugins);
    FString Json;
    return FJsonSerializer::Serialize(Request, TJsonWriterFactory<>::Create(&Json)) &&
        IFileManager::Get().MakeDirectory(*FPaths::GetPath(File), true) &&
        FFileHelper::SaveStringToFile(Json, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

static bool CanBuild()
{
    return !BuildTask.IsValid() || BuildTask.IsReady();
}

static void Build(bool bStage)
{
    if (!CanBuild()) return;
    const FText Title = bStage ? LOCTEXT("Stage", "Stage Mod Kit Project") : LOCTEXT("Pack", "Build Uncooked Asset Pak");
    FString Output;
    IDesktopPlatform* Desktop = FDesktopPlatformModule::Get();
    if (!Desktop || !Desktop->OpenDirectoryDialog(FSlateApplication::Get().FindBestParentWindowHandleForDialogs(nullptr),
        Title.ToString(), FPaths::ProjectDir(), Output)) return;
    if (!FEditorFileUtils::SaveDirtyPackages(true, true, true, false, false, false)) return;
    const FString Script = BuildScript();
    const FString Request = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ModKit") / (FGuid::NewGuid().ToString() + TEXT(".json")));
    if (!FPaths::FileExists(Script) || !WriteRequest(Request, bStage, Output))
    {
        FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("RequestError", "Cannot start the Mod Kit build. Check the plugin Scripts folder and project Saved directory."));
        return;
    }
    FAsyncTaskNotificationConfig Config;
    Config.TitleText = Title;
    Config.ProgressText = FText::FromString(Output);
    Config.bKeepOpenOnFailure = true;
    auto Notice = MakeShared<FAsyncTaskNotification, ESPMode::ThreadSafe>(Config);
    BuildTask = Async(EAsyncExecution::Thread, [Notice, Script, Request, Output, Title]
    {
        int32 Code = -1;
        FString StdOut, StdErr;
        const FString Args = FString::Printf(TEXT("-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"%s\" -Request \"%s\""), *Script, *Request);
        const bool bOK = FPlatformProcess::ExecProcess(TEXT("powershell.exe"), *Args, &Code, &StdOut, &StdErr) && Code == 0;
        IFileManager::Get().Delete(*Request);
        if (bOK)
        {
            UE_LOG(LogModManagerEditor, Display, TEXT("%s"), *StdOut);
        }
        else
        {
            UE_LOG(LogModManagerEditor, Error, TEXT("Mod Kit build failed (%d): %s\n%s"), Code, *StdErr, *StdOut);
        }
        Notice->SetComplete(Title, bOK ? FText::FromString(Output) : LOCTEXT("Error", "Build failed. See LogModManagerEditor in the Output Log."), bOK);
    });
}

void RegisterTools()
{
    if (!FPaths::FileExists(BuildScript())) return;
    MenusHandle = UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]
    {
        FToolMenuOwnerScoped Owner(TEXT("ModManager.ModKit"));
        FToolMenuSection& Section = UToolMenus::Get()->ExtendMenu("LevelEditor.MainMenu.Tools")->FindOrAddSection("ModManagerKit", LOCTEXT("Section", "Mod Kit"));
        Section.AddMenuEntry("BuildModKitPak", LOCTEXT("Pack", "Build Uncooked Asset Pak"), LOCTEXT("PackHint", "Archive saved project and project plugin assets for the editor."), FSlateIcon(),
            FUIAction(FExecuteAction::CreateStatic(&Build, false), FCanExecuteAction::CreateStatic(&CanBuild)));
        Section.AddMenuEntry("StageModKit", LOCTEXT("Stage", "Stage Mod Kit Project"), LOCTEXT("StageHint", "Build the asset Pak and assemble a Win64 editor project in a new folder."), FSlateIcon(),
            FUIAction(FExecuteAction::CreateStatic(&Build, true), FCanExecuteAction::CreateStatic(&CanBuild)));
    }));
}

void ShutdownTools()
{
    if (MenusHandle.IsValid())
    {
        UToolMenus::UnRegisterStartupCallback(MenusHandle);
        if (UToolMenus* Menus = UToolMenus::TryGet()) Menus->UnregisterOwnerByName(TEXT("ModManager.ModKit"));
    }
    if (BuildTask.IsValid()) BuildTask.Wait();
}
}
#undef LOCTEXT_NAMESPACE
#endif
