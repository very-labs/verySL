#pragma once

#include "Commandlets/Commandlet.h"
#include "VerySLGraphReferenceCommandlet.generated.h"

UCLASS()
class UVerySLGraphReferenceCommandlet final : public UCommandlet
{
    GENERATED_BODY()
public:
    UVerySLGraphReferenceCommandlet();
    int32 Main(const FString& Params) override;
};

UCLASS()
class UVerySLGraphExportCommandlet final : public UCommandlet
{
    GENERATED_BODY()
public:
    UVerySLGraphExportCommandlet();
    int32 Main(const FString& Params) override;
};
