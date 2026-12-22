#pragma once

#include "CoreMinimal.h"
#include "Features/IModularFeature.h"

class UField;

struct FVerySLBootstrapContext
{
    TConstArrayView<UField*> Types;
    const TSet<FString>& Modules;
    bool bProbeK2;
    bool bIncludeConfig;
};

struct FVerySLBootstrapRow
{
    FString Module;
    FString Key;
    TMap<FString, FString> Values;
};

// Register and unregister with IModularFeatures in the owning editor module's startup and shutdown.
class IVerySLBootstrapCollector : public IModularFeature
{
public:
    static FName FeatureName() { return TEXT("VerySLBootstrapCollector"); }
    virtual FString Domain() const = 0;
    virtual uint32 Version() const = 0;
    virtual bool Collect(const FVerySLBootstrapContext& Context, TArray<FVerySLBootstrapRow>& Rows,
                         FString& Error) const = 0;
};
