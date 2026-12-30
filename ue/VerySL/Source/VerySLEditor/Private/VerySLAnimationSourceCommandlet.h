#pragma once

#include "Commandlets/Commandlet.h"
#include "VerySLAnimationSourceCommandlet.generated.h"

UCLASS()
class UVerySLAnimationSourceCommandlet final : public UCommandlet
{
    GENERATED_BODY()

public:
    UVerySLAnimationSourceCommandlet();
    virtual int32 Main(const FString& Params) override;
};
