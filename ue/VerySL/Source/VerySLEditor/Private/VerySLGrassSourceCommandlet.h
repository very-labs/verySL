#pragma once

#include "Commandlets/Commandlet.h"
#include "VerySLGrassSourceCommandlet.generated.h"

UCLASS()
class UVerySLGrassSourceCommandlet final : public UCommandlet
{
    GENERATED_BODY()

public:
    UVerySLGrassSourceCommandlet();
    virtual int32 Main(const FString& Params) override;
};
