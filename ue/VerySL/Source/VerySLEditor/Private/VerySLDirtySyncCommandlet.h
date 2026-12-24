#pragma once

#include "Commandlets/Commandlet.h"
#include "VerySLDirtySyncCommandlet.generated.h"

struct FVerySLObjectVersion
{
    enum Type
    {
        Clean = 0,
        RescanAssetRegistry = 1 << 0,
        RecompileBlueprint = 1 << 1,
        RecompileMaterial = 1 << 2,
        ResavePackage = 1 << 3,
        AllDirtyFlags = RescanAssetRegistry | RecompileBlueprint | RecompileMaterial | ResavePackage,
    };

    static const FGuid GUID;
};

UCLASS()
class UVerySLDirtySyncCommandlet final : public UCommandlet
{
    GENERATED_BODY()

public:
    UVerySLDirtySyncCommandlet();
    virtual int32 Main(const FString& Params) override;
};
