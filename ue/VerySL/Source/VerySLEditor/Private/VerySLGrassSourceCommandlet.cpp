#include "VerySLGrassSourceCommandlet.h"

#include "Engine/StaticMesh.h"
#include "LandscapeGrassType.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "VerySLAssetStage.h"

namespace VerySLGrassSource
{
bool Run(const FString& Params)
{
    FString MeshPath, GrassPath, Stage, Amount;
    float Density = 0;
    const bool Verify = FParse::Param(*Params, TEXT("Verify"));
    if (!FParse::Value(*Params, TEXT("Stage="), Stage) || !VerySLAssetStage::Symbol(Stage) ||
        !FParse::Value(*Params, TEXT("Mesh="), MeshPath) || !FParse::Value(*Params, TEXT("Grass="), GrassPath) ||
        !GrassPath.StartsWith(TEXT("/Game/")) || !FParse::Value(*Params, TEXT("Density="), Amount) || !Amount.IsNumeric() ||
        !LexTryParseString(Density, *Amount) || !FMath::IsFinite(Density) || Density <= 0 || Density > 1000) return false;
    const FString Folder = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("VerySL"), TEXT("Grass"), Stage);
    if (FPaths::DirectoryExists(Folder) != Verify) return false;
    UStaticMesh* Mesh = VerySLAssetStage::Open<UStaticMesh>(MeshPath);
    if (!Mesh || !Mesh->GetNumSourceModels() || !Mesh->GetStaticMaterials().Num()) return false;
    ULandscapeGrassType* Grass = Verify ? VerySLAssetStage::Open<ULandscapeGrassType>(GrassPath, Folder) :
                                         VerySLAssetStage::Create<ULandscapeGrassType>(GrassPath);
    if (!Grass) return false;
    if (!Verify)
    {
        FGrassVariety& Variety = Grass->GrassVarieties.AddDefaulted_GetRef();
        Variety.GrassMesh = Mesh;
        Variety.GrassDensity.Default = Variety.GrassDensityQuality.Default = Density;
        Variety.StartCullDistance.Default = Variety.StartCullDistanceQuality.Default = 6000;
        Variety.EndCullDistance.Default = Variety.EndCullDistanceQuality.Default = 9000;
        Grass->PostEditChange();
    }
    if (Grass->GrassVarieties.Num() != 1 || !Grass->StateHash) return false;
    const FGrassVariety& Variety = Grass->GrassVarieties[0];
    if (Variety.GrassMesh != Mesh || Variety.GrassDensity.Default != Density || Variety.GrassDensityQuality.Default != Density ||
        Variety.GetStartCullDistance() != 6000 || Variety.GetEndCullDistance() != 9000) return false;
    UE_LOG(LogTemp, Display, TEXT("Landscape grass %s: %s, density %g, culling %d-%d"), *Grass->GetPathName(),
           *Mesh->GetPathName(), Density, Variety.GetStartCullDistance(), Variety.GetEndCullDistance());
    return Verify || VerySLAssetStage::Save(Grass, Folder);
}
}

UVerySLGrassSourceCommandlet::UVerySLGrassSourceCommandlet()
{
    IsClient = IsServer = false;
    IsEditor = LogToConsole = true;
}

int32 UVerySLGrassSourceCommandlet::Main(const FString& Params)
{
    if (VerySLGrassSource::Run(Params)) return 0;
    UE_LOG(LogTemp, Error, TEXT("Grass dependency validation failed. Use -Stage=ID -Mesh=/Mount/Path -Grass=/Game/Path -Density=N [-Verify]."));
    return 1;
}
