#pragma once

#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

namespace VerySLAssetStage
{
inline bool Symbol(const FString& Name)
{
    if (Name.IsEmpty() || Name.Len() > 128 || Name.Equals(TEXT("None"), ESearchCase::IgnoreCase)) return false;
    for (TCHAR C : Name) if (!FChar::IsAlnum(C) && C != TEXT('_')) return false;
    return true;
}

template<class T>
T* Open(const FString& Path, const FString& Folder = {})
{
    if (!FPackageName::IsValidLongPackageName(Path, true)) return nullptr;
    const FString Name = FPackageName::GetLongPackageAssetName(Path);
    const FString Object = Path + TEXT(".") + Name;
    T* Asset = nullptr;
    if (Folder.IsEmpty()) Asset = LoadObject<T>(nullptr, *Object);
    else
    {
        const FString Root = TEXT("/VerySLAssetStage/");
        const FString Disk = Folder / (Name + FPackageName::GetAssetPackageExtension());
        if (!FPaths::FileExists(Disk) || FindPackage(nullptr, *Path)) return nullptr;
        FPackageName::RegisterMountPoint(Root, Folder + TEXT("/"));
        UPackage* Package = CreatePackage(*Path);
        if (!Package || LoadPackage(Package, *(Root + Name), LOAD_None) != Package ||
            !FPaths::IsSamePath(Package->GetLoadedPath().GetLocalFullPath(), Disk)) return nullptr;
        Asset = FindObject<T>(Package, *Name);
    }
    return Asset && Asset->GetPathName() == Object && Asset->HasAllFlags(RF_Public | RF_Standalone) ? Asset : nullptr;
}

template<class T>
T* Create(const FString& Path)
{
    if (!Path.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Path) || FindPackage(nullptr, *Path) ||
        FPackageName::DoesPackageExist(Path)) return nullptr;
    UPackage* Package = CreatePackage(*Path);
    if (!Package) return nullptr;
    return NewObject<T>(Package, *FPackageName::GetLongPackageAssetName(Path), RF_Public | RF_Standalone | RF_Transactional);
}

inline bool Save(UObject* Asset, const FString& Folder)
{
    if (FPaths::DirectoryExists(Folder) || !IFileManager::Get().MakeDirectory(*Folder, true)) return false;
    const FString File = Folder / (Asset->GetName() + FPackageName::GetAssetPackageExtension());
    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    Args.SaveFlags = SAVE_KeepDirty;
    return UPackage::SavePackage(Asset->GetOutermost(), Asset, *File, Args) && FPaths::FileExists(File);
}
}
