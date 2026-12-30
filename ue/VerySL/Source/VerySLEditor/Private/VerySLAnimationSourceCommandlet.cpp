#include "VerySLAnimationSourceCommandlet.h"

#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimSequence.h"
#include "Animation/BlendProfile.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshLODSettings.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "VerySLAssetStage.h"

namespace VerySLAnimationSource
{
using VerySLAssetStage::Open;
using VerySLAssetStage::Save;
using VerySLAssetStage::Symbol;

bool Profile(const FString& Path, const FString& Name, const FString& Bones, float Scale, const FString& Folder, bool Verify)
{
    if (!Symbol(Name) || !FMath::IsFinite(Scale) || Scale <= 0 || FMath::IsNearlyEqual(Scale, 1.f)) return false;
    USkeleton* Skeleton = Open<USkeleton>(Path, Verify ? Folder : FString{});
    if (!Skeleton) return false;
    TArray<FString> Requested;
    Bones.ParseIntoArray(Requested, TEXT("+"), false);
    if (Requested.IsEmpty()) return false;
    TSet<int32> Indices;
    for (const FString& Bone : Requested)
    {
        if (!Symbol(Bone)) return false;
        const int32 Index = Skeleton->GetReferenceSkeleton().FindRawBoneIndex(FName(*Bone));
        if (Index == INDEX_NONE || Indices.Contains(Index)) return false;
        Indices.Add(Index);
    }
    const FName Key(*Name);
    if (!Verify)
    {
        Skeleton->GetOutermost()->FullyLoad();
        if (FindObject<UObject>(Skeleton, *Name)) return false;
        UBlendProfile* Created = Skeleton->CreateNewBlendProfile(Key);
        if (!Created) return false;
        for (int32 Index : Indices) Created->SetBoneBlendScale(Index, Scale, false, true);
    }
    const UBlendProfile* Result = Skeleton->GetBlendProfile(Key);
    if (!Result || Result->GetSkeleton() != Skeleton || Result->GetOuter() != Skeleton || !Result->HasAnyFlags(RF_Public) ||
        Result->GetName() != Name || Result->GetMode() != EBlendProfileMode::WeightFactor || Result->GetNumBlendEntries() != Indices.Num())
        return false;
    for (int32 Index : Indices) if (!FMath::IsNearlyEqual(Result->GetBoneBlendScale(Index), Scale)) return false;
    UE_LOG(LogTemp, Display, TEXT("Blend profile %s: %d bones, weight factor %g"), *Result->GetPathName(), Indices.Num(), Scale);
    return Verify || Save(Skeleton, Folder);
}

bool Pose(USkeletalMesh* Mesh, const FString& Path, const FString& Folder, bool Verify)
{
    if (!Path.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Path)) return false;
    const auto& Ref = Mesh->GetRefSkeleton();
    const int32 Count = Ref.GetRawBoneNum();
    if (!Count || Count != Ref.GetRawRefBonePose().Num()) return false;
    UAnimSequence* Result = nullptr;
    if (Verify) Result = Open<UAnimSequence>(Path, Folder);
    else
    {
        Result = VerySLAssetStage::Create<UAnimSequence>(Path);
        if (!Result) return false;
        Result->SetSkeleton(Mesh->GetSkeleton());
        Result->GetController().InitializeModel();
        if (!Result->CreateAnimation(Mesh)) return false;
    }
    if (!Result || Result->GetSkeleton() != Mesh->GetSkeleton()) return false;
    const auto* Data = Result->GetDataModel();
    if (!Data || Data->GetNumBoneTracks() != Count || Data->GetNumberOfFrames() != 1 || Data->GetNumberOfKeys() != 2) return false;
    TArray<FName> Names;
    Data->GetBoneTrackNames(Names);
    for (int32 Index = 0; Index < Count; ++Index)
    {
        const FName Bone = Ref.GetBoneName(Index);
        if (!Names.Contains(Bone) || Mesh->GetSkeleton()->GetReferenceSkeleton().FindRawBoneIndex(Bone) == INDEX_NONE) return false;
        for (int32 Frame = 0; Frame < 2; ++Frame)
            if (!Data->GetBoneTrackTransform(Bone, FFrameNumber(Frame)).Equals(Ref.GetRawRefBonePose()[Index], 0.001)) return false;
    }
    UE_LOG(LogTemp, Display, TEXT("Reference pose %s: %d tracks on %s"), *Result->GetPathName(), Count, *Mesh->GetSkeleton()->GetPathName());
    return Verify || Save(Result, Folder);
}

bool CheckLOD(USkeletalMesh* Mesh, const FString& Settings, const FString& Animation)
{
    const auto* LOD = Open<USkeletalMeshLODSettings>(Settings);
    const auto* Sequence = Open<UAnimSequence>(Animation);
    if (!LOD || !Sequence || Sequence->GetSkeleton() != Mesh->GetSkeleton() || !Sequence->GetDataModel() ||
        Sequence->GetDataModel()->GetNumberOfKeys() <= 0 || !LOD->GetNumberOfSettings()) return false;
    TSet<FName> Required;
    for (int32 Index = 0; Index < LOD->GetNumberOfSettings(); ++Index)
    {
        const auto& Item = LOD->GetSettingsForLODLevel(Index);
        for (const auto& Bone : Item.BoneList) Required.Add(Bone.BoneName);
        for (FName Bone : Item.BonesToPrioritize) Required.Add(Bone);
    }
    if (Required.IsEmpty()) return false;
    for (FName Bone : Required)
        if (Mesh->GetRefSkeleton().FindRawBoneIndex(Bone) == INDEX_NONE ||
            Mesh->GetSkeleton()->GetReferenceSkeleton().FindRawBoneIndex(Bone) == INDEX_NONE) return false;
    UE_LOG(LogTemp, Display, TEXT("LOD: %d distinct bones, %d groups, shared skeleton %s"), Required.Num(),
           LOD->GetNumberOfSettings(), *Mesh->GetSkeleton()->GetPathName());
    return true;
}

bool Run(const FString& Params)
{
    FString Skeleton, Mesh, Stage, Name, Bones, Path, Settings, Animation, Factor;
    const bool Verify = FParse::Param(*Params, TEXT("Verify"));
    FParse::Value(*Params, TEXT("Skeleton="), Skeleton);
    FParse::Value(*Params, TEXT("Mesh="), Mesh);
    FParse::Value(*Params, TEXT("Stage="), Stage);
    FParse::Value(*Params, TEXT("Profile="), Name);
    FParse::Value(*Params, TEXT("Bones="), Bones);
    FParse::Value(*Params, TEXT("Weight="), Factor);
    FParse::Value(*Params, TEXT("Pose="), Path);
    FParse::Value(*Params, TEXT("Settings="), Settings);
    FParse::Value(*Params, TEXT("Animation="), Animation);
    if (Skeleton.IsEmpty() == Mesh.IsEmpty()) return false;
    USkeletalMesh* Asset = Mesh.IsEmpty() ? nullptr : Open<USkeletalMesh>(Mesh);
    if (!Mesh.IsEmpty() && (!Asset || !Asset->GetSkeleton() || !Name.IsEmpty() || !Bones.IsEmpty() || !Factor.IsEmpty())) return false;
    if (!Settings.IsEmpty() || !Animation.IsEmpty())
        return Asset && !Verify && Stage.IsEmpty() && Path.IsEmpty() && CheckLOD(Asset, Settings, Animation);
    if (!Symbol(Stage)) return false;
    const FString Folder = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("VerySL"), TEXT("Animation"), Stage);
    if (FPaths::DirectoryExists(Folder) != Verify) return false;
    if (Asset) return Pose(Asset, Path, Folder, Verify);
    float Scale = 0;
    return Path.IsEmpty() && Factor.IsNumeric() && LexTryParseString(Scale, *Factor) && Profile(Skeleton, Name, Bones, Scale, Folder, Verify);
}
}

UVerySLAnimationSourceCommandlet::UVerySLAnimationSourceCommandlet()
{
    IsClient = IsServer = false;
    IsEditor = LogToConsole = true;
}

int32 UVerySLAnimationSourceCommandlet::Main(const FString& Params)
{
    if (VerySLAnimationSource::Run(Params)) return 0;
    UE_LOG(LogTemp, Error, TEXT("Animation dependency validation failed. Use -Stage=ID [-Verify] with -Skeleton=/Mount/Path "
           "-Profile=Name -Bones=A+B -Weight=Scale or -Mesh=/Mount/Path -Pose=/Game/Path. Check LOD with -Mesh= -Settings= -Animation=."));
    return 1;
}
