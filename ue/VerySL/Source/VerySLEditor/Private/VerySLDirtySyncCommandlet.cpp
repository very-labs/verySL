#include "VerySLDirtySyncCommandlet.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/Blueprint.h"
#include "HAL/FileManager.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Materials/Material.h"
#include "Misc/EngineVersionComparison.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/Archive.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Templates/UniquePtr.h"
#include "UObject/Package.h"
#include "UObject/PackageFileSummary.h"
#include "UObject/SavePackage.h"

const FGuid FVerySLObjectVersion::GUID(0x56534C30u, 0x4D455441u, 0x44415441u, 0x00000001u);

static FCustomVersionRegistration GRegisterVerySLObjectVersion(
    FVerySLObjectVersion::GUID,
    FVerySLObjectVersion::AllDirtyFlags,
    TEXT("VerySLObjectVersion"));

namespace
{

bool SavePackageAtomic(UPackage* Package, const FString& Filename)
{
    if (!Package) return false;
    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    Args.SaveFlags = SAVE_NoError;
    return UPackage::SavePackage(Package, nullptr, *Filename, Args);
}

bool ProcessSingleAction(const FString& FullPath, const FString& Action, FString& OutError)
{
    if (Action == TEXT("rescan_asset_registry"))
    {
        FAssetRegistryModule& ARM = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
        ARM.Get().ScanFilesSynchronous({FullPath}, true);
        return true;
    }

    FString LongPackageName;
    if (!FPackageName::TryConvertFilenameToLongPackageName(FullPath, LongPackageName))
    {
        OutError = FString::Printf(TEXT("cannot convert filename to package name: %s"), *FullPath);
        return false;
    }
    UPackage* Pkg = LoadPackage(nullptr, *LongPackageName, LOAD_None);
    if (!Pkg)
    {
        OutError = FString::Printf(TEXT("failed to load package: %s"), *LongPackageName);
        return false;
    }

    auto GatherPackageObjects = [](UPackage* Package, TArray<UObject*>& OutObjs)
    {
#if UE_VERSION_NEWER_THAN_OR_EQUAL(5, 8, 0)
        GetObjectsWithPackage(Package, OutObjs, EGetObjectsFlags::None);
#else
        GetObjectsWithPackage(Package, OutObjs, false);
#endif
    };

    if (Action == TEXT("recompile_blueprint"))
    {
        TArray<UObject*> Objs;
        GatherPackageObjects(Pkg, Objs);
        for (UObject* O : Objs)
        {
            if (UBlueprint* BP = Cast<UBlueprint>(O))
            {
                FKismetEditorUtilities::CompileBlueprint(BP);
            }
        }
        return SavePackageAtomic(Pkg, FullPath);
    }
    if (Action == TEXT("recompile_material"))
    {
        TArray<UObject*> Objs;
        GatherPackageObjects(Pkg, Objs);
        for (UObject* O : Objs)
        {
            if (UMaterial* Mat = Cast<UMaterial>(O))
            {
                Mat->PreEditChange(nullptr);
                Mat->PostEditChange();
            }
        }
        return SavePackageAtomic(Pkg, FullPath);
    }
    if (Action == TEXT("resave_package"))
    {
        return SavePackageAtomic(Pkg, FullPath);
    }

    OutError = FString::Printf(TEXT("unknown action: %s"), *Action);
    return false;
}

bool ProcessDirtyEntry(const TSharedPtr<FJsonObject>& Obj, FString& OutError)
{
    FString PackagePath;
    FString Action;
    if (!Obj.IsValid() ||
        !Obj->TryGetStringField(TEXT("package"), PackagePath) ||
        !Obj->TryGetStringField(TEXT("action"), Action))
    {
        OutError = TEXT("missing package or action");
        return false;
    }
    return ProcessSingleAction(FPaths::ConvertRelativePathToFull(PackagePath), Action, OutError);
}

int32 ReadVerySLDirtyFlagsFromFile(const FString& FilePath)
{
    TUniquePtr<FArchive> Ar(IFileManager::Get().CreateFileReader(*FilePath));
    if (!Ar.IsValid())
    {
        return 0;
    }
    FPackageFileSummary Summary;
    *Ar << Summary;
    if (Ar->IsError() || Summary.Tag != PACKAGE_FILE_TAG)
    {
        return 0;
    }
    const FCustomVersion* CV = Summary.GetCustomVersionContainer().GetVersion(FVerySLObjectVersion::GUID);
    return CV ? CV->Version : 0;
}

void ScanDirectoryForDirtyPackages(const FString& ScanDir, int32& OutSucceeded, int32& OutFailed)
{
    TArray<FString> Files;
    IFileManager::Get().FindFilesRecursive(Files, *ScanDir, TEXT("*.uasset"), true, false);
    TArray<FString> Maps;
    IFileManager::Get().FindFilesRecursive(Maps, *ScanDir, TEXT("*.umap"), true, false);
    Files.Append(Maps);

    for (const FString& File : Files)
    {
        const int32 Flags = ReadVerySLDirtyFlagsFromFile(File);
        if (Flags <= 0)
        {
            continue;
        }
        const FString FullPath = FPaths::ConvertRelativePathToFull(File);
        bool bOk = true;
        FString Err;
        if ((Flags & FVerySLObjectVersion::RescanAssetRegistry) != 0)
        {
            bOk = ProcessSingleAction(FullPath, TEXT("rescan_asset_registry"), Err) && bOk;
        }
        if ((Flags & FVerySLObjectVersion::RecompileBlueprint) != 0)
        {
            bOk = ProcessSingleAction(FullPath, TEXT("recompile_blueprint"), Err) && bOk;
        }
        if ((Flags & FVerySLObjectVersion::RecompileMaterial) != 0)
        {
            bOk = ProcessSingleAction(FullPath, TEXT("recompile_material"), Err) && bOk;
        }
        if ((Flags & FVerySLObjectVersion::ResavePackage) != 0 ||
            (Flags & (FVerySLObjectVersion::RecompileBlueprint | FVerySLObjectVersion::RecompileMaterial)) == 0)
        {
            bOk = ProcessSingleAction(FullPath, TEXT("resave_package"), Err) && bOk;
        }
        if (bOk)
        {
            ++OutSucceeded;
        }
        else
        {
            ++OutFailed;
            UE_LOG(LogTemp, Warning, TEXT("VerySLDirtySync: scanned asset failed (%s): %s"), *FullPath, *Err);
        }
    }
}

bool WriteManifestAtomic(const FString& Path, int32 Version, const TArray<TSharedPtr<FJsonValue>>& Remaining)
{
    TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
    Root->SetNumberField(TEXT("version"), Version);
    Root->SetArrayField(TEXT("entries"), Remaining);

    FString Text;
    TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
        TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
    if (!FJsonSerializer::Serialize(Root, Writer)) return false;

    const FString TempPath = Path + TEXT(".vsl.tmp");
    if (!FFileHelper::SaveStringToFile(Text, *TempPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
    {
        return false;
    }
    return IFileManager::Get().Move(*Path, *TempPath, true, true);
}

}  // namespace

UVerySLDirtySyncCommandlet::UVerySLDirtySyncCommandlet()
{
    IsClient = false;
    IsServer = false;
    IsEditor = true;
    LogToConsole = true;
}

int32 UVerySLDirtySyncCommandlet::Main(const FString& Params)
{
    FString ManifestPath;
    if (!FParse::Value(*Params, TEXT("-Manifest="), ManifestPath))
    {
        ManifestPath = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("VerySL"), TEXT("dirty_manifest.json"));
    }
    FString ScanDir;
    const bool bHasScanDir = FParse::Value(*Params, TEXT("-ScanDir="), ScanDir);
    const bool bScan = bHasScanDir || FParse::Param(*Params, TEXT("Scan"));
    if (bScan && ScanDir.IsEmpty())
    {
        ScanDir = FPaths::ProjectContentDir();
    }

    int32 Succeeded = 0;
    int32 Failed = 0;
    if (FPaths::FileExists(ManifestPath))
    {
        FString JsonText;
        if (!FFileHelper::LoadFileToString(JsonText, *ManifestPath))
        {
            UE_LOG(LogTemp, Error, TEXT("VerySLDirtySync: failed to read %s"), *ManifestPath);
            return 1;
        }

        TSharedPtr<FJsonObject> Root;
        TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonText);
        if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
        {
            UE_LOG(LogTemp, Error, TEXT("VerySLDirtySync: invalid JSON in %s"), *ManifestPath);
            return 2;
        }

        int32 Version = 1;
        Root->TryGetNumberField(TEXT("version"), Version);
        const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
        if (!Root->TryGetArrayField(TEXT("entries"), Entries) || !Entries)
        {
            UE_LOG(LogTemp, Error, TEXT("VerySLDirtySync: missing entries array"));
            return 2;
        }

        TArray<TSharedPtr<FJsonValue>> Remaining;
        for (const TSharedPtr<FJsonValue>& Val : *Entries)
        {
            FString Err;
            if (ProcessDirtyEntry(Val->AsObject(), Err))
            {
                ++Succeeded;
            }
            else
            {
                ++Failed;
                Remaining.Add(Val);
                UE_LOG(LogTemp, Warning, TEXT("VerySLDirtySync: entry failed: %s"), *Err);
            }
        }
        WriteManifestAtomic(ManifestPath, Version, Remaining);
    }

    if (bScan)
    {
        ScanDirectoryForDirtyPackages(ScanDir, Succeeded, Failed);
    }

    UE_LOG(LogTemp, Display, TEXT("VerySLDirtySync: %d succeeded, %d remaining"), Succeeded, Failed);
    return Failed == 0 ? 0 : 3;
}
