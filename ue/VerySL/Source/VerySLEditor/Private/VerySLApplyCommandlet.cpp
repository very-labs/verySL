#include "VerySLApplyCommandlet.h"

#include "VerySLApply.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "Dom/JsonObject.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Factories/MaterialFactoryNew.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "Hash/Blake3.h"
#include "Internationalization/StringTable.h"
#include "Internationalization/StringTableCore.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "WidgetBlueprint.h"

namespace VerySLApply
{
UObject* FContext::Find(const FString& Id) const
{
    if (Id.IsEmpty() || Id == TEXT("Asset")) return Asset;
    if (Id == TEXT("CDO"))
    {
        const UBlueprint* BP = Cast<UBlueprint>(Asset);
        return BP && BP->GeneratedClass ? BP->GeneratedClass->GetDefaultObject() : nullptr;
    }
    return Objects.FindRef(Id);
}

bool FContext::Bind(const FString& Id, UObject* Object, FString& Error)
{
    if (!IsValid(Object) || Object->GetOutermost() != Asset->GetOutermost() || Objects.Contains(Id))
    {
        Error = TEXT("missing, duplicate or foreign object binding");
        return false;
    }
    Objects.Add(Id, Object);
    return true;
}

namespace
{
using FHandler = bool(*)(FContext&, const FStep&, FString&);
struct FOperation
{
    const TCHAR* Name;
    const TCHAR* Required;
    const TCHAR* Optional;
    FHandler Handler;
};

const FOperation* Lookup(const FString& Kind)
{
    static const FOperation Operations[] = {
#define VSL_APPLY_STEP(Kind, Domain, Required, Optional) {TEXT(#Kind), TEXT(Required), TEXT(Optional), &Domain##Step},
#include "VerySLApplySteps.inl"
#undef VSL_APPLY_STEP
    };
    for (const FOperation& Op : Operations) if (Kind.Equals(Op.Name)) return &Op;
    return nullptr;
}

struct FPlan
{
    FString Package, ClassPath, Parent, RowStruct, SourceHash;
    TArray<FStep> Steps;
    FString ObjectName() const { return FPackageName::GetShortName(Package); }
    FString ObjectPath() const { return Package + TEXT(".") + ObjectName(); }
};

bool ReadPlan(const FString& File, FPlan& Plan)
{
    FString Text;
    if (IFileManager::Get().FileSize(*File) > 64 * 1024 * 1024 || !FFileHelper::LoadFileToString(Text, *File)) return false;
    TSharedPtr<FJsonObject> Root;
    const TArray<TSharedPtr<FJsonValue>>* Steps = nullptr;
    double Version = 0;
    if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root || Root->Values.Num() != 7 ||
        !Root->TryGetNumberField(TEXT("version"), Version) || Version != 1 ||
        !Root->TryGetStringField(TEXT("package"), Plan.Package) || !Plan.Package.StartsWith(TEXT("/Game/"), ESearchCase::CaseSensitive) ||
        !FPackageName::IsValidLongPackageName(Plan.Package) || Plan.Package.Len() > 512 ||
        !Root->TryGetStringField(TEXT("class"), Plan.ClassPath) || !Plan.ClassPath.StartsWith(TEXT("/Script/")) ||
        !Root->TryGetStringField(TEXT("parent"), Plan.Parent) || !Root->TryGetStringField(TEXT("rowStruct"), Plan.RowStruct) ||
        !Root->TryGetStringField(TEXT("sourceBlake3"), Plan.SourceHash) || (!Plan.SourceHash.IsEmpty() && Plan.SourceHash.Len() != 64) ||
        !Root->TryGetArrayField(TEXT("steps"), Steps) || Steps->IsEmpty() || Steps->Num() > 4096) return false;
    TSet<FString> Ids;
    for (const auto& Value : *Steps)
    {
        const TSharedPtr<FJsonObject>* Obj = nullptr;
        const TSharedPtr<FJsonObject>* Fields = nullptr;
        FStep& Step = Plan.Steps.AddDefaulted_GetRef();
        if (!Value || !Value->TryGetObject(Obj) || !*Obj || (*Obj)->Values.Num() != 3 ||
            !(*Obj)->TryGetStringField(TEXT("id"), Step.Id) || Step.Id.IsEmpty() || Step.Id.Len() > 128 ||
            Step.Id == TEXT("Asset") || Step.Id == TEXT("CDO") || Ids.Contains(Step.Id) ||
            !(*Obj)->TryGetStringField(TEXT("kind"), Step.Kind) || !(*Obj)->TryGetObjectField(TEXT("fields"), Fields) || !*Fields) return false;
        Ids.Add(Step.Id);
        const FOperation* Op = Lookup(Step.Kind);
        if (!Op) return false;
        TArray<FString> Required, Optional;
        FString(Op->Required).ParseIntoArrayWS(Required);
        FString(Op->Optional).ParseIntoArrayWS(Optional);
        for (const auto& Pair : (*Fields)->Values)
        {
            const FString Key(*Pair.Key);
            const auto Matches = [&Key](const FString& Other) { return Other.Equals(Key); };
            if ((!Required.ContainsByPredicate(Matches) && !Optional.ContainsByPredicate(Matches)) ||
                !Pair.Value || Pair.Value->Type != EJson::String) return false;
            FString Field = Pair.Value->AsString();
            const bool bLiteral = Key == TEXT("Value") || Key == TEXT("Default") || Key == TEXT("Notes");
            if ((!bLiteral && (Field.IsEmpty() || Field.Len() >= NAME_SIZE)) || Field.Len() != FCString::Strlen(*Field)) return false;
            Step.Fields.Add(Key, MoveTemp(Field));
        }
        for (const FString& Key : Required) if (!Step.Fields.Contains(Key)) return false;
    }
    return true;
}

UObject* Create(const FPlan& Plan)
{
    UClass* Class = FindObject<UClass>(nullptr, *Plan.ClassPath);
    if (!Class || Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists)) return nullptr;
    UPackage* Package = CreatePackage(*Plan.Package);
    if (!Package) return nullptr;
    const FName Name(*Plan.ObjectName());
    const EObjectFlags Flags = RF_Public | RF_Standalone | RF_Transactional;
    const bool bWidget = Class == UWidgetBlueprint::StaticClass();
    if (bWidget || Class == UBlueprint::StaticClass())
    {
        UClass* Parent = bWidget ? UUserWidget::StaticClass() : AActor::StaticClass();
        if (!Plan.Parent.IsEmpty()) Parent = LoadObject<UClass>(nullptr, *Plan.Parent);
        if (!Parent || !FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent) ||
            bWidget != Parent->IsChildOf(UUserWidget::StaticClass()) || (!bWidget && !Parent->IsChildOf(AActor::StaticClass()))) return nullptr;
        UBlueprint* BP = FKismetEditorUtilities::CreateBlueprint(Parent, Package, Name, BPTYPE_Normal, Class,
            bWidget ? UWidgetBlueprintGeneratedClass::StaticClass() : UBlueprintGeneratedClass::StaticClass());
        if (UWidgetBlueprint* Widget = Cast<UWidgetBlueprint>(BP); Widget && !Widget->WidgetTree)
            Widget->WidgetTree = NewObject<UWidgetTree>(Widget, TEXT("WidgetTree"), RF_Transactional);
        return BP;
    }
    if (Class == UDataTable::StaticClass())
    {
        UScriptStruct* Struct = LoadObject<UScriptStruct>(nullptr, *Plan.RowStruct);
        if (!Struct || !Struct->IsChildOf(FTableRowBase::StaticStruct())) return nullptr;
        UDataTable* Table = NewObject<UDataTable>(Package, Name, Flags);
        Table->RowStruct = Struct;
        return Table;
    }
    if (Class == UMaterial::StaticClass())
    {
        UFactory* Factory = NewObject<UMaterialFactoryNew>();
        return Factory->FactoryCreateNew(Class, Package, Name, Flags, nullptr, GWarn);
    }
    if (Class == UMaterialInstanceConstant::StaticClass() || Class == UStringTable::StaticClass() || Class->IsChildOf(UDataAsset::StaticClass()) ||
        Plan.ClassPath == TEXT("/Script/PhysicsCore.PhysicalMaterial"))
        return NewObject<UObject>(Package, Class, Name, Flags);
    return nullptr;
}

TSet<FString> Inventory(UObject* Asset, const FPlan& Plan)
{
    TSet<FString> Keys;
    if (UBlueprint* BP = Cast<UBlueprint>(Asset))
    {
        for (const auto& Variable : BP->NewVariables)
            Keys.Add(TEXT("variable:") + Variable.VarName.ToString() + TEXT(":") + Variable.VarGuid.ToString());
        if (BP->SimpleConstructionScript)
            for (const USCS_Node* Node : BP->SimpleConstructionScript->GetAllNodes())
                if (Node && Node->ComponentClass)
                    Keys.Add(TEXT("component:") + Node->GetVariableName().ToString() + TEXT(":") + Node->ComponentClass->GetPathName());
        TMap<FGuid, FString> Removed;
        TMap<FString, FGuid> BoundNodes;
        TSet<FString> Disconnected;
        auto Edge = [](FGuid From, const FString& Output, FGuid To, const FString& Input)
        {
            return From.ToString() + TEXT(":") + Output + TEXT("->") + To.ToString() + TEXT(":") + Input;
        };
        for (const auto& Step : Plan.Steps)
        {
            FGuid Guid;
            if (Step.Kind == TEXT("RemoveNode") && FGuid::Parse(Step.Get(TEXT("Guid")), Guid))
                Removed.Add(Guid, Step.Fields.Contains(TEXT("Graph")) ? Step.Get(TEXT("Graph")) : TEXT("EventGraph"));
            if ((Step.Kind == TEXT("Event") || Step.Kind == TEXT("Call")) && FGuid::Parse(Step.Get(TEXT("Guid")), Guid))
                BoundNodes.Add(Step.Id, Guid);
            if (Step.Kind == TEXT("Disconnect"))
                Disconnected.Add(Edge(BoundNodes.FindRef(Step.Get(TEXT("From"))), Step.Get(TEXT("Output")),
                    BoundNodes.FindRef(Step.Get(TEXT("To"))), Step.Get(TEXT("Input"))));
        }
        TArray<UEdGraph*> Graphs;
        BP->GetAllGraphs(Graphs);
        for (UEdGraph* Graph : Graphs)
        {
            if (!IsValid(Graph) || Graph->HasAnyFlags(RF_Transient)) continue;
            const FString Key = TEXT("graph:") + Graph->GetPathName(BP);
            Keys.Add(Key);
            for (UEdGraphNode* Node : Graph->Nodes)
            {
                if (!IsValid(Node) || !Node->NodeGuid.IsValid() || Removed.FindRef(Node->NodeGuid) == Graph->GetName()) continue;
                const FString NodeKey = Key + TEXT(":") + Node->NodeGuid.ToString() + TEXT(":") + Node->GetClass()->GetPathName();
                Keys.Add(NodeKey);
                for (const UEdGraphPin* Pin : Node->Pins)
                {
                    if (!Pin || Pin->Direction != EGPD_Output) continue;
                    for (const UEdGraphPin* Link : Pin->LinkedTo)
                    {
                        const UEdGraphNode* Other = Link ? Link->GetOwningNode() : nullptr;
                        if (!IsValid(Other) || Removed.FindRef(Other->NodeGuid) == Graph->GetName()) continue;
                        const FString Pins = Edge(Node->NodeGuid, Pin->PinName.ToString(), Other->NodeGuid, Link->PinName.ToString());
                        if (!Disconnected.Contains(Pins)) Keys.Add(Key + TEXT(":") + Pins);
                    }
                }
            }
        }
        if (UWidgetBlueprint* WBP = Cast<UWidgetBlueprint>(BP); WBP && WBP->WidgetTree)
        {
            TArray<UWidget*> Widgets;
            WBP->WidgetTree->GetAllWidgets(Widgets);
            for (const UWidget* Widget : Widgets) if (Widget) Keys.Add(TEXT("widget:") + Widget->GetName() + TEXT(":") + Widget->GetClass()->GetPathName());
        }
    }
    if (UMaterial* Mat = Cast<UMaterial>(Asset))
        for (UMaterialExpression* Expr : Mat->GetExpressions()) if (Expr)
            Keys.Add(TEXT("expression:") + Expr->MaterialExpressionGuid.ToString() + TEXT(":") + Expr->GetClass()->GetPathName());
    if (UDataTable* Table = Cast<UDataTable>(Asset))
    {
        TSet<FName> Removed;
        for (const auto& Step : Plan.Steps) if (Step.Kind == TEXT("RemoveRow")) Removed.Add(FName(*Step.Get(TEXT("Name"))));
        for (const auto& Row : Table->GetRowMap()) if (!Removed.Contains(Row.Key)) Keys.Add(TEXT("row:") + Row.Key.ToString());
    }
    if (UStringTable* Strings = Cast<UStringTable>(Asset))
    {
        Strings->GetStringTable()->EnumerateSourceStrings([&](const FString& Key, const FString&, const FString&)
        {
            if (!Plan.Steps.ContainsByPredicate([&](const FStep& Step)
                { return Step.Kind == TEXT("RemoveString") && Key.Equals(Step.Get(TEXT("Key"))); }))
                Keys.Add(TEXT("string:") + Key);
            return true;
        });
    }
    return Keys;
}

bool Execute(UObject* Asset, const FPlan& Plan, bool bVerify, FString& Error)
{
    FContext Context;
    Context.Asset = Asset;
    Context.bVerify = bVerify;
    auto Run = [&](const FStep& Step)
    {
        if (Lookup(Step.Kind)->Handler(Context, Step, Error)) return true;
        Error = Step.Id + TEXT(" (") + Step.Kind + TEXT("): ") + Error;
        return false;
    };
    UBlueprint* BP = Cast<UBlueprint>(Asset);
    TArray<const FStep*> Defaults;
    for (const FStep& Step : Plan.Steps)
    {
        if (BP && Step.Get(TEXT("Target")) == TEXT("CDO") && Step.Kind != TEXT("Subobject")) Defaults.Add(&Step);
        else if (!Run(Step)) return false;
        if (BP && !bVerify && Step.Kind == TEXT("Variable") && Step.Fields.Contains(TEXT("Default"))) Defaults.Add(&Step);
    }
    if (BP)
    {
        if (!bVerify)
        {
            FCompilerResultsLog Log;
            FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipSave, &Log);
            if (Log.NumErrors) { Error = TEXT("blueprint compilation failed"); return false; }
        }
        if (!BP->GeneratedClass || BP->Status == BS_Error) { Error = TEXT("invalid generated class"); return false; }
        for (const FStep* Step : Defaults)
        {
            if (Step->Kind == TEXT("Variable"))
            {
                FStep Write{Step->Id, TEXT("Set"), {{TEXT("Target"), TEXT("CDO")}, {TEXT("Field"), Step->Get(TEXT("Name"))},
                    {TEXT("Value"), Step->Get(TEXT("Default"))}}};
                if (!Run(Write)) return false;
            }
            else if (!Run(*Step)) return false;
        }
    }
    if (!bVerify && Asset->IsA<UMaterialInterface>()) Asset->PostEditChange();
    return true;
}

UObject* OpenStage(const FPlan& Plan, const FString& Folder)
{
    if (FindPackage(nullptr, *Plan.Package)) return nullptr;
    const FString Root = TEXT("/VerySLStage/");
    FPackageName::RegisterMountPoint(Root, Folder + TEXT("/"));
    UPackage* Package = CreatePackage(*Plan.Package);
    if (!Package || LoadPackage(Package, *(Root + Plan.ObjectName()), LOAD_None) != Package) return nullptr;
    const FString Disk = Folder / (Plan.ObjectName() + FPackageName::GetAssetPackageExtension());
    if (!FPaths::IsSamePath(Package->GetLoadedPath().GetLocalFullPath(), Disk)) return nullptr;
    return FindObject<UObject>(Package, *Plan.ObjectName());
}

bool Process(const FPlan& Plan, const FString& Stage, bool bVerify, bool bPublished, bool bInventory, FString& Error)
{
    const FString Filename = FPackageName::LongPackageNameToFilename(Plan.Package, FPackageName::GetAssetPackageExtension());
    const bool bCreate = !bVerify && Plan.SourceHash.IsEmpty();
    const FString Folder = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("VerySL"), TEXT("Stages"), Stage);
    if (!bVerify)
    {
        if (FPaths::DirectoryExists(Folder)) { Error = TEXT("stage already exists"); return false; }
        if (bCreate)
        {
            if (FPaths::FileExists(Filename) || FPackageName::DoesPackageExist(Plan.Package) || FindPackage(nullptr, *Plan.Package))
            { Error = TEXT("creation target already exists"); return false; }
        }
        else
        {
            TArray64<uint8> Bytes;
            if (!FFileHelper::LoadFileToArray(Bytes, *Filename) ||
                !LexToString(FBlake3::HashBuffer(Bytes.GetData(), Bytes.Num())).Equals(Plan.SourceHash, ESearchCase::IgnoreCase))
            { Error = TEXT("missing or stale baseline"); return false; }
        }
    }
    UObject* Asset = bCreate ? Create(Plan) : (bVerify && !bPublished ? OpenStage(Plan, Folder) : LoadObject<UObject>(nullptr, *Plan.ObjectPath()));
    if (!IsValid(Asset) || !Asset->GetPathName().Equals(Plan.ObjectPath()) || !Asset->GetClass()->GetPathName().Equals(Plan.ClassPath) || !Asset->IsAsset())
    { Error = TEXT("asset creation, identity or class check failed"); return false; }
    UBlueprint* BP = Cast<UBlueprint>(Asset);
    UDataTable* Table = Cast<UDataTable>(Asset);
    if ((!Plan.Parent.IsEmpty() && (!BP || !BP->ParentClass || BP->ParentClass->GetPathName() != Plan.Parent)) ||
        (!Plan.RowStruct.IsEmpty() && (!Table || !Table->GetRowStruct() || Table->GetRowStruct()->GetPathName() != Plan.RowStruct)))
    { Error = TEXT("unexpected blueprint parent or row type"); return false; }
    const FString Guard = Folder / TEXT("inventory.json");
    TSet<FString> Before;
    if (bVerify)
    {
        FString Text;
        TArray<TSharedPtr<FJsonValue>> Items;
        if (!FFileHelper::LoadFileToString(Text, *Guard) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Items))
        { Error = TEXT("missing protection inventory"); return false; }
        for (const auto& Item : Items) Before.Add(Item->AsString());
    }
    else
    {
        if (bCreate) FAssetRegistryModule::AssetCreated(Asset);
        Before = Inventory(Asset, Plan);
        if (!bInventory && !Execute(Asset, Plan, false, Error)) return false;
    }
    if (!bInventory && !Execute(Asset, Plan, true, Error)) return false;
    const TSet<FString> After = Inventory(Asset, Plan);
    for (const FString& Key : Before) if (!After.Contains(Key)) { Error = TEXT("lost protected item: ") + Key; return false; }
    if (bVerify) return true;
    TArray<TSharedPtr<FJsonValue>> Items;
    for (const FString& Key : After) Items.Add(MakeShared<FJsonValueString>(Key));
    FString Text;
    if (!IFileManager::Get().MakeDirectory(*Folder, true) || !FJsonSerializer::Serialize(Items, TJsonWriterFactory<>::Create(&Text)) ||
        !FFileHelper::SaveStringToFile(Text, *Guard, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
    { Error = TEXT("cannot stage protection inventory"); return false; }
    if (bInventory) return true;
    const FString Staged = Folder / FPaths::GetCleanFilename(Filename);
    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    if (!UPackage::SavePackage(Asset->GetOutermost(), Asset, *Staged, Args) || !FPaths::FileExists(Staged))
    { Error = TEXT("cannot save staged package"); return false; }
    return true;
}
}
}

UVerySLApplyCommandlet::UVerySLApplyCommandlet()
{
    IsClient = IsServer = false;
    IsEditor = LogToConsole = true;
}

int32 UVerySLApplyCommandlet::Main(const FString& Params)
{
    FString File, Stage, Error;
    FGuid Id;
    VerySLApply::FPlan Plan;
    const bool bVerify = FParse::Param(*Params, TEXT("Verify"));
    const bool bPublished = FParse::Param(*Params, TEXT("Published"));
    const bool bInventory = FParse::Param(*Params, TEXT("Inventory"));
    if ((bPublished && !bVerify) || !FParse::Value(*Params, TEXT("Plan="), File) || !FParse::Value(*Params, TEXT("Stage="), Stage) ||
        !FGuid::ParseExact(Stage, EGuidFormats::Digits, Id) || !Id.IsValid() || !VerySLApply::ReadPlan(File, Plan) ||
        (bInventory && (bVerify || Plan.SourceHash.IsEmpty())))
    {
        UE_LOG(LogTemp, Error, TEXT("VerySLApply: expected -Plan=<plan.json> -Stage=<32 hex digits> [-Verify]"));
        return 2;
    }
    if (!VerySLApply::Process(Plan, Stage, bVerify, bPublished, bInventory, Error))
    {
        UE_LOG(LogTemp, Error, TEXT("VerySLApply: %s: %s"), *Plan.Package, *Error);
        return 1;
    }
    UE_LOG(LogTemp, Display, TEXT("VerySLApply: %s %s (%d steps)"), bVerify ? TEXT("verified") : bInventory ? TEXT("inventory") : TEXT("staged"), *Plan.Package, Plan.Steps.Num());
    return 0;
}
