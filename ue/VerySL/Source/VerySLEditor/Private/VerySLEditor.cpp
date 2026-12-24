#include "VerySLBootstrapCommandlet.h"
#include "VerySLDirtySyncCommandlet.h"

#include "CoreGlobals.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/EngineVersion.h"
#include "Misc/EngineVersionComparison.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"

namespace
{

bool IsAutoExportOnStartEnabled()
{
    const FString Env = FPlatformMisc::GetEnvironmentVariable(TEXT("VSL_AUTO_EXPORT_BOOTSTRAP_EDITOR"));
    if (Env.Equals(TEXT("1")) || Env.Equals(TEXT("true"), ESearchCase::IgnoreCase))
    {
        return true;
    }
    bool bEnabled = false;
    if (GConfig && GConfig->GetBool(TEXT("VerySL"), TEXT("bAutoExportBootstrapOnEditorStart"), bEnabled, GEditorIni))
    {
        return bEnabled;
    }
    return false;
}

FString BuildModuleFingerprint()
{
    TArray<FModuleStatus> Statuses;
    FModuleManager::Get().QueryModules(Statuses);
    TArray<FString> Loaded;
    Loaded.Reserve(Statuses.Num());
    for (const FModuleStatus& Status : Statuses)
    {
        if (Status.bIsLoaded)
        {
            Loaded.Add(Status.Name);
        }
    }
    Loaded.Sort();
    return FEngineVersion::Current().ToString() + TEXT("\n") + FString::Join(Loaded, TEXT("\n")) + TEXT("\n");
}

void RunIncrementalBootstrapExport()
{
    if (IsRunningCommandlet() || !IsAutoExportOnStartEnabled())
    {
        return;
    }

    FString OutDir = FPlatformMisc::GetEnvironmentVariable(TEXT("VSL_BOOTSTRAP_OUT"));
    if (OutDir.IsEmpty())
    {
        OutDir = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("VerySL"), TEXT("bootstrap"));
    }
    const FString OutFile = FPaths::Combine(OutDir, TEXT("latest.vsl"));
    const FString FingerprintFile = FPaths::Combine(OutDir, TEXT(".fingerprint"));
    const FString Fingerprint = BuildModuleFingerprint();

    FString Previous;
    if (FPaths::FileExists(OutFile) &&
        FFileHelper::LoadFileToString(Previous, *FingerprintFile) &&
        Previous == Fingerprint)
    {
        return;
    }

    UVerySLBootstrapCommandlet* Cmd = NewObject<UVerySLBootstrapCommandlet>();
    if (!Cmd)
    {
        return;
    }
    const FString Params = FString::Printf(TEXT("-Out=\"%s\""), *OutFile);
    if (Cmd->Main(Params) == 0)
    {
        IFileManager::Get().MakeDirectory(*OutDir, true);
        FFileHelper::SaveStringToFile(Fingerprint, *FingerprintFile,
                                      FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
    }
}

bool IsAutoDirtySyncOnStartEnabled()
{
    const FString Env = FPlatformMisc::GetEnvironmentVariable(TEXT("VSL_AUTO_PROCESS_DIRTY_MANIFEST"));
    if (Env.Equals(TEXT("1")) || Env.Equals(TEXT("true"), ESearchCase::IgnoreCase))
    {
        return true;
    }
    bool bEnabled = false;
    if (GConfig && GConfig->GetBool(TEXT("VerySL"), TEXT("bAutoProcessDirtyManifest"), bEnabled, GEditorIni))
    {
        return bEnabled;
    }
    return false;
}

void RunDirtyManifestSync()
{
    if (IsRunningCommandlet() || !IsAutoDirtySyncOnStartEnabled())
    {
        return;
    }
    FString ManifestPath = FPlatformMisc::GetEnvironmentVariable(TEXT("VSL_DIRTY_MANIFEST"));
    if (ManifestPath.IsEmpty())
    {
        ManifestPath = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("VerySL"), TEXT("dirty_manifest.json"));
    }
    if (!FPaths::FileExists(ManifestPath))
    {
        return;
    }
    UVerySLDirtySyncCommandlet* Cmd = NewObject<UVerySLDirtySyncCommandlet>();
    if (!Cmd)
    {
        return;
    }
    Cmd->Main(FString::Printf(TEXT("-Manifest=\"%s\""), *ManifestPath));
}

void OnVerySLPostEngineInit()
{
    RunIncrementalBootstrapExport();
    RunDirtyManifestSync();
}

}  // namespace

class FVerySLEditorModule final : public IModuleInterface
{
public:
    virtual void StartupModule() override
    {
        if (!IsRunningCommandlet())
        {
#if UE_VERSION_NEWER_THAN_OR_EQUAL(5, 8, 0)
            PostEngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddStatic(&OnVerySLPostEngineInit);
#else
            PostEngineInitHandle = FCoreDelegates::OnPostEngineInit.AddStatic(&OnVerySLPostEngineInit);
#endif
        }
    }

    virtual void ShutdownModule() override
    {
        if (PostEngineInitHandle.IsValid())
        {
#if UE_VERSION_NEWER_THAN_OR_EQUAL(5, 8, 0)
            FCoreDelegates::GetOnPostEngineInit().Remove(PostEngineInitHandle);
#else
            FCoreDelegates::OnPostEngineInit.Remove(PostEngineInitHandle);
#endif
            PostEngineInitHandle.Reset();
        }
    }

private:
    FDelegateHandle PostEngineInitHandle;
};

IMPLEMENT_MODULE(FVerySLEditorModule, VerySLEditor)
