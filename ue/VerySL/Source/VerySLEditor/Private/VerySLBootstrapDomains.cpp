#include "VerySLBootstrapDomains.h"

#include "BlueprintNodeSpawner.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Features/IModularFeatures.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "Hash/Blake3.h"
#include "Interfaces/IPluginManager.h"
#include "K2Node.h"
#include "Misc/EngineVersion.h"
#include "Modules/ModuleManager.h"
#include "Serialization/CustomVersion.h"
#include "UObject/Package.h"

namespace VerySLBootstrap
{
static const TCHAR* Boolean(bool Value) { return Value ? TEXT("true") : TEXT("false"); }

static FString Row(const FString& Module)
{
    return TEXT("\n    { Module = ") + Quote(Module);
}

static FString Digest(const FString& File)
{
    if (File.IsEmpty()) return {};
    TUniquePtr<FArchive> Input(IFileManager::Get().CreateFileReader(*File));
    if (!Input || Input->TotalSize() <= 0) return {};
    FBlake3 Hash;
    TArray<uint8> Buffer;
    Buffer.SetNumUninitialized(256 * 1024);
    for (int64 Left = Input->TotalSize(); Left > 0; )
    {
        const int64 Size = FMath::Min<int64>(Buffer.Num(), Left);
        Input->Serialize(Buffer.GetData(), Size);
        if (Input->IsError()) return {};
        Hash.Update(Buffer.GetData(), Size);
        Left -= Size;
    }
    return LexToString(Hash.Finalize());
}

static void BuildModules(FString& Out, const FVerySLBootstrapContext& Context)
{
    TMap<FName, TSharedPtr<IPlugin>> Owners;
    for (const auto& Plugin : IPluginManager::Get().GetEnabledPlugins())
        for (const auto& Module : Plugin->GetDescriptor().Modules) Owners.Add(Module.Name, Plugin);
    TMap<FString, FString> Digests;
    auto CachedDigest = [&](const FString& File)
    {
        if (auto* Known = Digests.Find(File)) return *Known;
        return Digests.Add(File, Digest(File));
    };
    TArray<FString> Modules = Context.Modules.Array();
    Modules.Sort();
    Out += TEXT("\n  BuildModules = [");
    for (const FString& Module : Modules)
    {
        const FName Name(*Module);
        const auto Plugin = Owners.FindRef(Name);
        const FString Platform = FPlatformProperties::PlatformName();
        FModuleStatus Status;
        auto& Manager = FModuleManager::Get();
        FString Binary = Manager.QueryModule(Name, Status) ? CachedDigest(Status.FilePath) : FString();
        FString ResolvedPath;
        if (Binary.IsEmpty() && Manager.ModuleExists(*Module, &ResolvedPath)) Binary = CachedDigest(ResolvedPath);
        const FString Descriptor = Plugin ? CachedDigest(Plugin->GetDescriptorFileName()) : FString();
        const FString Source = FEngineVersion::Current().ToString() + TEXT("|") + Platform + TEXT("|") + Module
            + TEXT("|") + Binary + TEXT("|") + Descriptor;
        FTCHARToUTF8 Bytes(*Source);
        const FString Fingerprint = LexToString(FBlake3::HashBuffer(Bytes.Get(), Bytes.Length()));
        Out += Row(Module) + TEXT(", Platform = ") + Quote(Platform);
        Out += TEXT(", Plugin = ") + Quote(Plugin ? Plugin->GetName() : FString());
        Out += TEXT(", PluginVersion = ") + Quote(Plugin ? Plugin->GetDescriptor().VersionName : FString());
        Out += TEXT(", Fingerprint = ") + Quote(Fingerprint);
        Out += TEXT(", BinaryAvailable = ");
        Out += Boolean(!Binary.IsEmpty());
        Out += TEXT(" }");
    }
    Out += TEXT("\n  ]");
}

static void CustomVersions(FString& Out)
{
    auto Versions = FCurrentCustomVersions::GetAll().GetAllVersions();
    Versions.Sort([](const FCustomVersion& A, const FCustomVersion& B) { return A.Key < B.Key; });
    Out += TEXT("\n  CustomVersions = [");
    for (const auto& Version : Versions)
    {
        Out += Row(TEXT("Core")) + TEXT(", Guid = ") + Quote(Version.Key.ToString(EGuidFormats::Digits));
        Out += TEXT(", Name = ") + Quote(Version.GetFriendlyName().ToString());
        Out.Appendf(TEXT(", Version = %d }"), Version.Version);
    }
    Out += TEXT("\n  ]");
}

enum class ETemplateShape : uint8 { Fixed, Initial };

static bool Probe(FString& Actions, UClass* Class, const FString& Module, ETemplateShape Shape)
{
    UBlueprint* Blueprint = NewObject<UBlueprint>(GetTransientPackage(), NAME_None, RF_Transient);
    Blueprint->ParentClass = AActor::StaticClass();
    UEdGraph* Graph = NewObject<UEdGraph>(Blueprint, TEXT("EventGraph"), RF_Transient);
    Graph->Schema = UEdGraphSchema_K2::StaticClass();
    Blueprint->UbergraphPages.Add(Graph);
    auto* Spawner = UBlueprintNodeSpawner::Create(Class, Blueprint);
    const auto* Node = Spawner ? Spawner->Invoke(Graph, {}, FVector2D::ZeroVector) : nullptr;
    if (!Node || Node->Pins.IsEmpty()) return false;
    FString Action = Row(Module) + TEXT(", Class = ") + Quote(Class->GetPathName());
    Action.Appendf(TEXT(", Action = \"Default\", Graph = \"EventGraph\", Static = %s, Pins = ["),
        Boolean(Shape == ETemplateShape::Fixed));
    for (const UEdGraphPin* Pin : Node->Pins)
    {
        if (!Pin || Pin->PinType.IsMap() || Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard) return false;
        const auto& Type = Pin->PinType;
        if (Pin != Node->Pins[0]) Action += TEXT(",");
        Action += TEXT(" { Name = ") + Quote(Pin->PinName.ToString());
        Action += Pin->Direction == EGPD_Output ? TEXT(", Direction = \"Out\"") : TEXT(", Direction = \"In\"");
        Action += TEXT(", Category = ") + Quote(Type.PinCategory.ToString());
        Action += TEXT(", Subcategory = ") + Quote(Type.PinSubCategory.IsNone() ? FString() : Type.PinSubCategory.ToString());
        Action += TEXT(", TypeObject = ") + Quote(Type.PinSubCategoryObject.IsValid() ? Type.PinSubCategoryObject->GetPathName() : FString());
        Action.Appendf(TEXT(", Container = %d, Default = "), int32(Type.ContainerType));
        Action += Quote(Pin->GetDefaultAsString());
        Action.Appendf(TEXT(", Hidden = %s, Reference = %s, Const = %s }"), Boolean(Pin->bHidden), Boolean(Type.bIsReference), Boolean(Type.bIsConst));
    }
    Actions += Action + TEXT(" ] }");
    return true;
}

static void K2Nodes(FString& Out, const FVerySLBootstrapContext& Context)
{
    // Initial shapes can change after placement. Never use them to reconstruct a saved instance.
    static const TMap<FString, ETemplateShape> Templates = {
        {TEXT("/Script/BlueprintGraph.K2Node_IfThenElse"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_Self"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_InputTouch"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_InputKey"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_InputAction"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_LoadAsset"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_LoadAssetClass"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_LoadAssets"), ETemplateShape::Fixed},
        {TEXT("/Script/BlueprintGraph.K2Node_ExecutionSequence"), ETemplateShape::Initial},
        {TEXT("/Script/BlueprintGraph.K2Node_MultiGate"), ETemplateShape::Initial},
        {TEXT("/Script/BlueprintGraph.K2Node_DoOnceMultiInput"), ETemplateShape::Initial},
        {TEXT("/Script/BlueprintGraph.K2Node_FormatText"), ETemplateShape::Initial},
        {TEXT("/Script/BlueprintGraph.K2Node_SwitchInteger"), ETemplateShape::Initial},
        {TEXT("/Script/BlueprintGraph.K2Node_SwitchName"), ETemplateShape::Initial},
        {TEXT("/Script/BlueprintGraph.K2Node_SwitchString"), ETemplateShape::Initial}
    };
    FString Actions;
    Out += TEXT("\n  K2Nodes = [");
    for (UField* Field : Context.Types)
    {
        auto* Class = Cast<UClass>(Field);
        if (!Class || Class == UK2Node::StaticClass() || !Class->IsChildOf(UK2Node::StaticClass())) continue;
        const FString Path = Class->GetPathName();
        FString Module = Class->GetOutermost()->GetName();
        Module.RemoveFromStart(TEXT("/Script/"));
        const bool bAbstract = Class->HasAnyClassFlags(CLASS_Abstract);
        FString Status = TEXT("Unsupported"), Reason;
        if (bAbstract) Reason = TEXT("AbstractClass");
        else if (!Context.bProbeK2) { Status = TEXT("Disabled"); Reason = TEXT("ProbeK2NotRequested"); }
        else if (const auto* Shape = Templates.Find(Path))
        {
            if (Probe(Actions, Class, Module, *Shape)) Status = TEXT("Probed");
            else Reason = TEXT("InvalidTemplate");
        }
        else Reason = TEXT("NoSafeStaticProbe");
        Out += Row(Module) + TEXT(", Class = ") + Quote(Path) + TEXT(", Super = ") + Quote(Class->GetSuperClass()->GetPathName());
        Out.Appendf(TEXT(", Abstract = %s"), Boolean(bAbstract));
        Out += TEXT(", Status = ") + Quote(Status) + TEXT(", Reason = ") + Quote(Reason) + TEXT(" }");
    }
    Out += TEXT("\n  ]\n  K2Actions = [") + Actions + TEXT("\n  ]");
}

static bool Extensions(FString& Out, const FVerySLBootstrapContext& Context)
{
    auto Collectors = IModularFeatures::Get().GetModularFeatureImplementations<IVerySLBootstrapCollector>(
        IVerySLBootstrapCollector::FeatureName());
    Collectors.Sort([](const auto& A, const auto& B) { return A.Domain() < B.Domain(); });
    Out += TEXT("\n  Extensions = [");
    FString Previous;
    for (const auto* Collector : Collectors)
    {
        const FString Domain = Collector->Domain();
        if (Domain.IsEmpty() || Domain == Previous || !Collector->Version())
        {
            UE_LOG(LogTemp, Error, TEXT("Invalid or duplicate VerySL domain '%s'"), *Domain);
            return false;
        }
        Previous = Domain;
        TArray<FVerySLBootstrapRow> Rows;
        FString Error;
        if (!Collector->Collect(Context, Rows, Error))
        {
            UE_LOG(LogTemp, Error, TEXT("VerySL collector %s failed: %s"), *Domain, *Error);
            return false;
        }
        Rows.Sort([](const auto& A, const auto& B) { return A.Module == B.Module ? A.Key < B.Key : A.Module < B.Module; });
        const FVerySLBootstrapRow* Last = nullptr;
        for (const auto& Entry : Rows)
        {
            if (!Context.Modules.Contains(Entry.Module) || Entry.Key.IsEmpty() ||
                (Last && Last->Module == Entry.Module && Last->Key == Entry.Key))
            {
                UE_LOG(LogTemp, Error, TEXT("Invalid or duplicate VerySL row %s/%s/%s"), *Domain, *Entry.Module, *Entry.Key);
                return false;
            }
            Last = &Entry;
            Out += Row(Entry.Module) + TEXT(", Domain = ") + Quote(Domain);
            Out.Appendf(TEXT(", Version = %u, Key = "), Collector->Version());
            Out += Quote(Entry.Key) + TEXT(", Values = [");
            TArray<FString> Names;
            Entry.Values.GetKeys(Names);
            Names.Sort();
            for (const FString& Name : Names)
            {
                if (Name != Names[0]) Out += TEXT(",");
                Out += TEXT(" { Name = ") + Quote(Name) + TEXT(", Value = ") + Quote(Entry.Values[Name]) + TEXT(" }");
            }
            Out += TEXT(" ] }");
        }
    }
    Out += TEXT("\n  ]");
    return true;
}
}

bool VerySLCollectBootstrapDomains(FString& Out, const FVerySLBootstrapContext& Context)
{
    VerySLBootstrap::BuildModules(Out, Context);
    VerySLBootstrap::CustomVersions(Out);
    VerySLBootstrap::K2Nodes(Out, Context);
    return VerySLBootstrap::Extensions(Out, Context);
}
