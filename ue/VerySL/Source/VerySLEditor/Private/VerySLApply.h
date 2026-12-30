#pragma once

#include "CoreMinimal.h"

namespace VerySLApply
{
struct FStep
{
    FString Id;
    FString Kind;
    TMap<FString, FString> Fields;

    const FString& Get(const TCHAR* Key) const
    {
        static const FString Empty;
        const FString* Found = Fields.Find(Key);
        return Found ? *Found : Empty;
    }
};

struct FContext
{
    UObject* Asset = nullptr;
    bool bVerify = false;
    TMap<FString, UObject*> Objects;

    UObject* Find(const FString& Id) const;
    bool Bind(const FString& Id, UObject* Object, FString& Error);
};

bool PropertyStep(FContext& Context, const FStep& Step, FString& Error);
bool BlueprintStep(FContext& Context, const FStep& Step, FString& Error);
bool MaterialStep(FContext& Context, const FStep& Step, FString& Error);
}
