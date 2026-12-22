#include "VerySLGraphReferenceCommandlet.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/Blueprint.h"
#include "K2Node_Event.h"
#include "Misc/FileHelper.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonWriter.h"
#include "UObject/UnrealType.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "HAL/FileManager.h"
#include "Misc/EngineVersion.h"
#include "Misc/PackageName.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Variable.h"
#include "UObject/GarbageCollection.h"

static bool WriteGraphs(const UBlueprint* Blueprint, FString& Text, bool Envelope);

UVerySLGraphReferenceCommandlet::UVerySLGraphReferenceCommandlet()
{
    IsClient = IsServer = false;
    IsEditor = LogToConsole = true;
}

int32 UVerySLGraphReferenceCommandlet::Main(const FString& Params)
{
    FString Asset, Out, Text;
    if (!FParse::Value(*Params, TEXT("Asset="), Asset) || !FParse::Value(*Params, TEXT("Out="), Out) ||
        !Out.EndsWith(TEXT(".json")))
    {
        UE_LOG(LogTemp, Error, TEXT("Expected -Asset=<Blueprint object path> -Out=<reference.json>"));
        return 1;
    }
    const UBlueprint* Blueprint = LoadObject<UBlueprint>(nullptr, *Asset);
    if (!Blueprint) return 2;
    if (!WriteGraphs(Blueprint, Text, false)) return 3;
    return FFileHelper::SaveStringToFile(Text, *Out, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) ? 0 : 4;
}

static bool WriteGraphs(const UBlueprint* Blueprint, FString& Text, bool Envelope)
{
    auto Json = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
    if (Envelope)
    {
        Json->WriteObjectStart();
        Json->WriteValue(TEXT("version"), 1);
        Json->WriteValue(TEXT("engine"), FEngineVersion::Current().ToString());
        Json->WriteValue(TEXT("asset"), Blueprint->GetPathName());
        Json->WriteValue(TEXT("parentClass"), GetPathNameSafe(Blueprint->ParentClass.Get()));
        Json->WriteArrayStart(TEXT("graphs"));
    }
    else Json->WriteArrayStart();
    for (const UEdGraph* Graph : Blueprint->UbergraphPages)
    {
        if (!Graph) return false;
        Json->WriteObjectStart();
        Json->WriteValue(TEXT("guid"), Graph->GraphGuid.ToString());
        Json->WriteValue(TEXT("graph"), Graph->GetName());
        Json->WriteValue(TEXT("kind"), TEXT("event"));
        Json->WriteArrayStart(TEXT("nodes"));
        for (const UEdGraphNode* Node : Graph->Nodes)
        {
            if (!Node) return false;
            Json->WriteObjectStart();
            Json->WriteValue(TEXT("name"), Node->GetName());
            Json->WriteValue(TEXT("class"), Node->GetClass()->GetPathName());
            Json->WriteValue(TEXT("guid"), Node->NodeGuid.ToString());
            Json->WriteValue(TEXT("x"), Node->NodePosX);
            Json->WriteValue(TEXT("y"), Node->NodePosY);
            Json->WriteValue(TEXT("comment"), Node->NodeComment);
            auto Member = [&](const TCHAR* Key, const FMemberReference& Ref)
            {
                Json->WriteValue(Key, Ref.GetMemberName().ToString());
                Json->WriteValue(TEXT("owner"), GetPathNameSafe(Ref.GetMemberParentClass()));
                Json->WriteValue(TEXT("selfContext"), Ref.IsSelfContext());
                Json->WriteValue(TEXT("memberGuid"), Ref.GetMemberGuid().ToString());
            };
            if (const auto* Custom = Cast<UK2Node_CustomEvent>(Node))
                Json->WriteValue(TEXT("customEvent"), Custom->CustomFunctionName.ToString());
            else if (const auto* Event = Cast<UK2Node_Event>(Node)) Member(TEXT("event"), Event->EventReference);
            else if (const auto* Call = Cast<UK2Node_CallFunction>(Node)) Member(TEXT("function"), Call->FunctionReference);
            else if (const auto* Var = Cast<UK2Node_Variable>(Node)) Member(TEXT("variable"), Var->VariableReference);
            if (Node->GetClass()->GetPathName() == TEXT("/Script/InputBlueprintNodes.K2Node_EnhancedInputAction"))
            {
                const auto* Field = FindFProperty<FObjectPropertyBase>(Node->GetClass(), TEXT("InputAction"));
                if (!Field) return false;
                const UObject* Action = Field->GetObjectPropertyValue_InContainer(Node);
                Json->WriteValue(TEXT("inputAction"), Action ? Action->GetPathName() : FString());
            }
            Json->WriteArrayStart(TEXT("pins"));
            for (const UEdGraphPin* Pin : Node->Pins)
            {
                if (!Pin) return false;
                Json->WriteObjectStart();
                Json->WriteValue(TEXT("id"), Pin->PinId.ToString());
                Json->WriteValue(TEXT("name"), Pin->PinName.ToString());
                Json->WriteValue(TEXT("category"), Pin->PinType.PinCategory.ToString());
                Json->WriteValue(TEXT("output"), Pin->Direction == EGPD_Output);
                const auto& Type = Pin->PinType;
                Json->WriteValue(TEXT("subcategory"), Type.PinSubCategory.ToString());
                Json->WriteValue(TEXT("typeObject"), GetPathNameSafe(Type.PinSubCategoryObject.Get()));
                Json->WriteValue(TEXT("container"), int32(Type.ContainerType));
                Json->WriteValue(TEXT("reference"), bool(Type.bIsReference));
                Json->WriteValue(TEXT("const"), bool(Type.bIsConst));
                if (Type.IsMap())
                {
                    Json->WriteValue(TEXT("valueCategory"), Type.PinValueType.TerminalCategory.ToString());
                    Json->WriteValue(TEXT("valueSubcategory"), Type.PinValueType.TerminalSubCategory.ToString());
                    Json->WriteValue(TEXT("valueObject"), GetPathNameSafe(Type.PinValueType.TerminalSubCategoryObject.Get()));
                }
                Json->WriteValue(TEXT("default"), Pin->DefaultValue);
                Json->WriteValue(TEXT("defaultObject"), GetPathNameSafe(Pin->DefaultObject));
                Json->WriteValue(TEXT("defaultText"), Pin->DefaultTextValue.ToString());
                Json->WriteValue(TEXT("autogenerated"), Pin->AutogeneratedDefaultValue);
                Json->WriteValue(TEXT("hidden"), bool(Pin->bHidden));
                Json->WriteValue(TEXT("orphaned"), bool(Pin->bOrphanedPin));
                if (Pin->ParentPin) Json->WriteValue(TEXT("parentPin"), Pin->ParentPin->PinId.ToString());
                Json->WriteArrayStart(TEXT("links"));
                for (const UEdGraphPin* Peer : Pin->LinkedTo)
                {
                    if (!Peer || !Peer->GetOwningNode()) return false;
                    Json->WriteValue(Peer->GetOwningNode()->GetName() + TEXT(".") + Peer->PinId.ToString());
                }
                Json->WriteArrayEnd();
                Json->WriteObjectEnd();
            }
            Json->WriteArrayEnd();
            Json->WriteObjectEnd();
        }
        Json->WriteArrayEnd();
        Json->WriteObjectEnd();
    }
    Json->WriteArrayEnd();
    if (Envelope) Json->WriteObjectEnd();
    return Json->Close();
}

UVerySLGraphExportCommandlet::UVerySLGraphExportCommandlet()
{
    IsClient = IsServer = false;
    IsEditor = LogToConsole = true;
}

int32 UVerySLGraphExportCommandlet::Main(const FString& Params)
{
    FString Asset, Root, Out;
    FParse::Value(*Params, TEXT("Asset="), Asset);
    FParse::Value(*Params, TEXT("Root="), Root);
    if (Asset.IsEmpty() == Root.IsEmpty() || !FParse::Value(*Params, TEXT("Out="), Out) || !Out.EndsWith(TEXT(".jsonl")))
    {
        UE_LOG(LogTemp, Error, TEXT("Specify -Root=/Game or -Asset=<object path> and -Out=<file.jsonl>"));
        return 1;
    }
    TArray<FString> Paths;
    if (!Asset.IsEmpty()) Paths.Add(Asset);
    else
    {
        Root.RemoveFromEnd(TEXT("/"));
        if (!FPackageName::IsValidLongPackageName(Root / TEXT("Example"), true)) return 1;
        auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
        Registry.SearchAllAssets(true);
        FARFilter Filter;
        Filter.PackagePaths.Add(FName(*Root));
        Filter.ClassPaths.Add(UBlueprint::StaticClass()->GetClassPathName());
        Filter.bRecursivePaths = Filter.bRecursiveClasses = true;
        TArray<FAssetData> Assets;
        Registry.GetAssets(Filter, Assets);
        for (const auto& Data : Assets) Paths.Add(Data.GetObjectPathString());
        Paths.Sort();
    }
    if (!Paths.Num()) { UE_LOG(LogTemp, Error, TEXT("No blueprints under %s"), *Root); return 2; }
    auto& Files = IFileManager::Get();
    const FString Temp = Out + TEXT(".") + FGuid::NewGuid().ToString() + TEXT(".tmp");
    TUniquePtr<FArchive> File(Files.CreateFileWriter(*Temp));
    if (!File) return 4;
    int32 Count = 0;
    for (const FString& Path : Paths)
    {
        const auto* BP = LoadObject<UBlueprint>(nullptr, *Path);
        FString Record;
        if (!BP || !WriteGraphs(BP, Record, true)) { UE_LOG(LogTemp, Error, TEXT("Failed to export %s"), *Path); break; }
        Record += TEXT("\n");
        FTCHARToUTF8 Bytes(*Record);
        File->Serialize((void*)Bytes.Get(), Bytes.Length());
        if (File->IsError()) break;
        if (++Count % 64 == 0) CollectGarbage(RF_NoFlags);
    }
    const bool Complete = File->Close() && !File->IsError() && Count == Paths.Num();
    File.Reset();
    if (!Complete || !Files.Move(*Out, *Temp, true))
    {
        Files.Delete(*Temp);
        return 4;
    }
    UE_LOG(LogTemp, Display, TEXT("Exported %d blueprints to %s"), Count, *Out);
    return 0;
}
