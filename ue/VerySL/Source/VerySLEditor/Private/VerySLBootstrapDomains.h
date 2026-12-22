#pragma once

#include "IVerySLBootstrapCollector.h"

namespace VerySLBootstrap
{
    FString Quote(const FString& Text);
}

bool VerySLCollectBootstrapDomains(FString& Out, const FVerySLBootstrapContext& Context);
