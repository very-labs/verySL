using UnrealBuildTool;

public class VerySLEditor : ModuleRules
{
    public VerySLEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject" });
        PrivateDependencyModuleNames.AddRange(new[] {
            "Engine", "UMG", "UMGEditor", "RHI", "Json", "BlueprintGraph", "AssetRegistry", "Projects",
            "UnrealEd", "MaterialEditor", "KismetCompiler", "Landscape"
        });
    }
}
