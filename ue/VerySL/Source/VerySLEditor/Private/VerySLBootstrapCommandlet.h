#pragma once

#include "Commandlets/Commandlet.h"
#include "VerySLBootstrapCommandlet.generated.h"

UCLASS()
class UVerySLBootstrapCommandlet final : public UCommandlet
{
    GENERATED_BODY()

public:
    UVerySLBootstrapCommandlet();
    virtual int32 Main(const FString& Params) override;
};
