#pragma once

#include "Commandlets/Commandlet.h"
#include "VerySLApplyCommandlet.generated.h"

UCLASS()
class UVerySLApplyCommandlet final : public UCommandlet
{
    GENERATED_BODY()

public:
    UVerySLApplyCommandlet();
    virtual int32 Main(const FString& Params) override;
};
