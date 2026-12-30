#include "VerySLBootstrapCommandlet.h"
#include "VerySLBootstrapDomains.h"

#include "Components/PanelWidget.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "HAL/FileManager.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialExpression.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Serialization/MemoryWriter.h"
#include "UObject/CoreRedirects.h"
#include "UObject/Package.h"
#include "UObject/PropertyOptional.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

FString VerySLBootstrap::Quote(const FString& Text)
{
    FString Result(TEXT("\""));
    for (TCHAR Ch : Text)
    {
        if (Ch == '"' || Ch == '\\') Result.AppendChar('\\');
        if (Ch < 32) Result.Appendf(TEXT("\\u%04x"), uint32(Ch));
        else Result.AppendChar(Ch);
    }
    Result.AppendChar('"');
    return Result;
}

namespace
{
using VerySLBootstrap::Quote;

FString Flags(uint64 Bits)
{
    return FString::Printf(TEXT("\"0x%016llx\""), static_cast<unsigned long long>(Bits));
}

template<class T>
void Metadata(FString& Out, const T* Field)
{
    for (const TCHAR* Key : { TEXT("DisplayName"), TEXT("Category"), TEXT("WorldContext"),
        TEXT("DeterminesOutputType"), TEXT("ExpandEnumAsExecs"), TEXT("AutoCreateRefTerm"),
        TEXT("BlueprintInternalUseOnly"), TEXT("BlueprintType"), TEXT("Hidden"), TEXT("DeprecatedFunction"),
        TEXT("ExpandBoolAsExecs"), TEXT("DynamicOutputParam"), TEXT("DefaultToSelf"), TEXT("HideSelfPin"),
        TEXT("HidePin"), TEXT("InternalUseParam"), TEXT("AdvancedDisplay"), TEXT("Latent"), TEXT("LatentInfo"),
        TEXT("ArrayParm"), TEXT("ArrayTypeDependentParams"), TEXT("CustomStructureParam"), TEXT("SetParam"),
        TEXT("MapParam"), TEXT("MapKeyParam"), TEXT("MapValueParam"), TEXT("CompactNodeTitle"),
        TEXT("CommutativeAssociativeBinaryOperator"), TEXT("ExposeOnSpawn"), TEXT("BlueprintAutocast"),
        TEXT("BlueprintProtected"), TEXT("CallableWithoutWorldContext"), TEXT("ShowWorldContextPin") })
    {
        if (Field->HasMetaData(Key)) Out += TEXT(", ") + FString(Key) + TEXT(" = ") + Quote(Field->GetMetaData(Key));
    }
}

void Property(FString& Out, const FProperty* P, const UFunction* Owner = nullptr)
{
    Out += TEXT("{ Name = ") + Quote(P->GetName()) + TEXT(", Kind = ") + Quote(P->GetClass()->GetName());
    Out += TEXT(", Flags = ") + Flags(P->GetPropertyFlags());
    if (P->ArrayDim != 1) Out.Appendf(TEXT(", ArrayDim = %d"), P->ArrayDim);
    if (Owner)
    {
        const TCHAR* Dir = P->HasAnyPropertyFlags(CPF_ReturnParm) ? TEXT("Return") :
            P->HasAnyPropertyFlags(CPF_ConstParm) ? TEXT("In") :
            P->HasAnyPropertyFlags(CPF_ReferenceParm) ? TEXT("Ref") :
            P->HasAnyPropertyFlags(CPF_OutParm) ? TEXT("Out") : TEXT("In");
        Out += TEXT(", Direction = ") + Quote(Dir);
        const FString Key = TEXT("CPP_Default_") + P->GetName();
        if (Owner->HasMetaData(*Key)) Out += TEXT(", Default = ") + Quote(Owner->GetMetaData(*Key));
    }
    const UObject* Target = nullptr;
    if (auto* A = CastField<FArrayProperty>(P)) { Out += TEXT(", Element = "); Property(Out, A->Inner); }
    else if (auto* S = CastField<FSetProperty>(P)) { Out += TEXT(", Element = "); Property(Out, S->ElementProp); }
    else if (auto* M = CastField<FMapProperty>(P))
    {
        Out += TEXT(", Key = "); Property(Out, M->KeyProp);
        Out += TEXT(", Value = "); Property(Out, M->ValueProp);
    }
    else if (auto* O = CastField<FOptionalProperty>(P)) { Out += TEXT(", Value = "); Property(Out, O->GetValueProperty()); }
    else if (auto* Struct = CastField<FStructProperty>(P)) Target = Struct->Struct;
    else if (auto* Enum = CastField<FEnumProperty>(P)) Target = Enum->GetEnum();
    else if (auto* Byte = CastField<FByteProperty>(P)) Target = Byte->Enum;
    else if (auto* Class = CastField<FClassProperty>(P)) Target = Class->MetaClass;
    else if (auto* Soft = CastField<FSoftClassProperty>(P)) Target = Soft->MetaClass;
    else if (auto* Object = CastField<FObjectPropertyBase>(P)) Target = Object->PropertyClass;
    else if (auto* Interface = CastField<FInterfaceProperty>(P)) Target = Interface->InterfaceClass;
    else if (auto* Delegate = CastField<FDelegateProperty>(P)) Target = Delegate->SignatureFunction;
    else if (auto* Multi = CastField<FMulticastDelegateProperty>(P)) Target = Multi->SignatureFunction;
    if (Target) Out += TEXT(", Target = ") + Quote(Target->GetPathName());
    for (const TCHAR* Key : { TEXT("AllowedClasses"), TEXT("DisallowedClasses"), TEXT("ExactClass"), TEXT("MustImplement"),
        TEXT("GetAllowedClasses"), TEXT("GetDisallowedClasses"), TEXT("RequiredAssetDataTags"), TEXT("DisallowedAssetDataTags") })
        if (P->HasMetaData(Key)) Out += TEXT(", ") + FString(Key) + TEXT(" = ") + Quote(P->GetMetaData(Key));
    Metadata(Out, P);
    Out += TEXT(" }");
}

void Fields(FString& Out, const UStruct* Struct, const UFunction* Function = nullptr)
{
    Out += Function ? TEXT(", Parameters = [") : TEXT(", Fields = [");
    for (TFieldIterator<FProperty> It(Struct, EFieldIterationFlags::None); It; ++It)
    {
        if (Function && !It->HasAnyPropertyFlags(CPF_Parm)) continue;
        Out += TEXT("\n            ");
        Property(Out, *It, Function);
    }
    Out += TEXT("]");
    if (Function) return;
    bool bAny = false;
    for (TFieldIterator<FProperty> It(Struct, EFieldIterationFlags::IncludeDeprecated); It; ++It)
    {
        if (!It->HasAnyPropertyFlags(CPF_Deprecated) || It->HasAnyPropertyFlags(CPF_SkipSerialization)) continue;
        if (!bAny) Out += TEXT(", DeprecatedFields = [");
        bAny = true;
        Out += TEXT("\n            ");
        Property(Out, *It);
    }
    if (bAny) Out += TEXT("]");
}

void FunctionRecord(FString& Out, const UFunction* Fn)
{
    Out += TEXT(", Flags = ") + Flags(Fn->FunctionFlags);
    Metadata(Out, Fn);
    Fields(Out, Fn, Fn);
}

void DefaultValues(FString& Out, const UStruct* Type, UObject* Object, const uint8* Memory, bool bIncludeConfig)
{
    Out += TEXT(", Values = [");
    // Read inherited fields from this instance, including overrides made by derived constructors.
    for (TFieldIterator<FProperty> It(Type, EFieldIterationFlags::IncludeSuper); It; ++It)
    {
        const FProperty* P = *It;
        if (P->HasAnyPropertyFlags(CPF_Transient | CPF_SkipSerialization)) continue;
        // Gameplay tags initialize this field from the local project directory at startup.
        if (P->GetFName() == TEXT("ConfigFileName") && Type->GetPathName() == TEXT("/Script/GameplayTags.GameplayTagsSettings"))
            continue;
        const bool bConfig = P->HasAnyPropertyFlags(CPF_Config | CPF_GlobalConfig);
        if (bConfig && !bIncludeConfig) continue;
        for (int32 Index = 0; Index < P->ArrayDim; ++Index)
        {
            const void* Data = Object ? P->ContainerPtrToValuePtr<void>(Object, Index)
                                      : P->ContainerPtrToValuePtr<void>(Memory, Index);
            FString Value;
            if (const auto* Float = CastField<FFloatProperty>(P))
                Value = FString::Printf(TEXT("%.9g"), double(Float->GetPropertyValue(Data)));
            else if (const auto* Double = CastField<FDoubleProperty>(P))
                Value = FString::Printf(TEXT("%.17g"), Double->GetPropertyValue(Data));
            else
                P->ExportTextItem_Direct(Value, Data, nullptr, Object, PPF_Delimited | PPF_SerializedAsImportText);
            Out += TEXT("\n        { Name = ") + Quote(P->GetName());
            if (bConfig) Out += TEXT(", Config = true");
            if (P->ArrayDim > 1) Out.Appendf(TEXT(", Index = %d"), Index);
            Out += TEXT(", Value = ") + Quote(Value) + TEXT(" }");
        }
    }
    Out += TEXT("] }");
}

void ObjectDefaults(FString& Out, UObject* Object, bool bIncludeConfig)
{
    Out += TEXT("\n    { Class = ") + Quote(Object->GetClass()->GetPathName());
    Out += TEXT(", Object = ") + Quote(Object->GetPathName());
    DefaultValues(Out, Object->GetClass(), Object, nullptr, bIncludeConfig);
}

void StructDefaults(FString& Out, const UScriptStruct* Type, bool bIncludeConfig)
{
    const int32 Alignment = Type->GetMinAlignment();
    TArray<uint8> Storage;
    Storage.SetNumZeroed(Type->GetStructureSize() + Alignment);
    uint8* Memory = Align(Storage.GetData(), Alignment);
    Type->InitializeStruct(Memory);
    Out += TEXT("\n    { Struct = ") + Quote(Type->GetPathName());
    DefaultValues(Out, Type, nullptr, Memory, bIncludeConfig);
    Type->DestroyStruct(Memory);
}

bool MaterialPins(FString& Out, UMaterialExpression* Expression)
{
    TMap<const void*, FString> FieldsByAddress;
    for (TFieldIterator<FProperty> It(Expression->GetClass(), EFieldIterationFlags::IncludeSuper); It; ++It)
    {
        if (const auto* Field = CastField<FStructProperty>(*It))
        {
            for (int32 I = 0; I < Field->ArrayDim; ++I)
            {
                const FString Suffix = Field->ArrayDim > 1 ? FString::Printf(TEXT("[%d]"), I) : FString();
                FieldsByAddress.Add(Field->ContainerPtrToValuePtr<void>(Expression, I), Field->GetName() + Suffix);
            }
        }
        else if (const auto* Array = CastField<FArrayProperty>(*It); Array && Array->Inner->IsA<FStructProperty>())
        {
            FScriptArrayHelper Items(Array, Array->ContainerPtrToValuePtr<void>(Expression));
            for (int32 I = 0; I < Items.Num(); ++I)
                FieldsByAddress.Add(Items.GetRawPtr(I), Array->GetName() + FString::Printf(TEXT("[%d]"), I));
        }
    }
    Out += TEXT("\n    { Class = ") + Quote(Expression->GetClass()->GetPathName()) + TEXT(", Inputs = [");
    for (int32 I = 0; ; ++I)
    {
        const FExpressionInput* Input = Expression->GetInput(I);
        if (!Input) break;
        if (I >= 4096)
        {
            UE_LOG(LogTemp, Error, TEXT("Input enumeration exceeded 4096 pins on %s"), *Expression->GetPathName());
            return false;
        }
        const FName Name = Expression->GetInputName(I);
        Out += TEXT("\n        { Name = ") + Quote(Name.IsNone() ? FString() : Name.ToString());
        if (const FString* Key = FieldsByAddress.Find(Input)) Out += TEXT(", Field = ") + Quote(*Key);
        Out += TEXT(" }");
    }
    Out += TEXT("], Outputs = [");
    for (const FExpressionOutput& Pin : Expression->Outputs)
    {
        Out += TEXT("\n        { Name = ") + Quote(Pin.OutputName.IsNone() ? FString() : Pin.OutputName.ToString());
        if (Pin.Mask) Out.Appendf(TEXT(", Mask = %d"), int32(Pin.MaskR | Pin.MaskG << 1 | Pin.MaskB << 2 | Pin.MaskA << 3));
        Out += TEXT(" }");
    }
    Out += TEXT("] }");
    return true;
}

void MaterialAttributes(FString& Out)
{
    using Map = FMaterialAttributeDefinitionMap;
    const UEnum* Properties = StaticEnum<EMaterialProperty>();
    for (int32 I = 0; I < MP_MAX; ++I)
    {
        const EMaterialProperty Property = static_cast<EMaterialProperty>(I);
        if (Property == MP_CustomOutput || Map::GetAttributeName(Property).IsEmpty()) continue;
        const FVector4f Value = Map::GetDefaultValue(Property);
        Out += TEXT("\n    { Name = ") + Quote(Map::GetAttributeName(Property));
        Out += TEXT(", Property = ") + Quote(Properties->GetNameStringByValue(I));
        Out += TEXT(", DisplayName = ") + Quote(Map::GetDisplayNameForMaterial(Property, nullptr).ToString());
        Out += TEXT(", Guid = ") + Quote(Map::GetID(Property).ToString(EGuidFormats::Digits));
        Out.Appendf(TEXT(", ValueType = %llu, Frequency = %d, Default = [%.9g, %.9g, %.9g, %.9g] }"),
            static_cast<unsigned long long>(Map::GetValueType(Property)), int32(Map::GetShaderFrequency(Property)),
            double(Value.X), double(Value.Y), double(Value.Z), double(Value.W));
    }
}

void Redirects(FString& Out, const TArray<UField*>& Types)
{
    using FlagsType = ECoreRedirectFlags;
    using RedirectName = FCoreRedirectObjectName;
    TSet<FString> Rows;
    auto Add = [&](const TCHAR* Kind, const FString& Old, const FString& New)
    {
        if (!Old.IsEmpty() && !New.IsEmpty() && !Old.Equals(New, ESearchCase::IgnoreCase))
            Rows.Add(TEXT("\n    { Kind = ") + Quote(Kind) + TEXT(", Old = ") + Quote(Old) + TEXT(", New = ") + Quote(New) + TEXT(" }"));
    };
    auto Visit = [&](const TCHAR* Kind, FlagsType Flag, const RedirectName& Target)
    {
        TArray<RedirectName> Previous;
        FCoreRedirects::FindPreviousNames(Flag, Target, Previous);
        // Reverse queries include package moves for every member of the destination package.
        Previous.RemoveAll([&](const RedirectName& Old)
        {
            TArray<const FCoreRedirect*> Matches;
            FCoreRedirects::GetMatchingRedirects(Flag, Old, Matches);
            return !Matches.ContainsByPredicate([Flag](const FCoreRedirect* Redirect)
            {
                return EnumHasAnyFlags(Redirect->RedirectFlags, Flag) && Redirect->OldName != Redirect->NewName;
            }) || !(FCoreRedirects::GetRedirectedName(Flag, Old) == Target);
        });
        for (const RedirectName& Old : Previous)
            Add(Kind, Old.ToString(), Target.ToString());
        if (Flag != FlagsType::Type_Enum) return;
        Previous.Add(Target);
        for (const RedirectName& Old : Previous)
        {
            const auto* Values = FCoreRedirects::GetValueRedirects(Flag, Old);
            if (!Values) continue;
            auto Qualified = [](const RedirectName& Type, const FString& Value)
            {
                const int32 Scope = Value.Find(TEXT("::"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
                return Type.ToString() + TEXT("::") + (Scope < 0 ? Value : Value.Mid(Scope + 2));
            };
            for (const auto& Value : *Values)
                if (!Value.Key.IsEmpty() && !Value.Value.IsEmpty())
                    Add(TEXT("EnumValue"), Qualified(Old, Value.Key), Qualified(Target, Value.Value));
        }
    };
    TSet<const UPackage*> Packages;
    for (const UField* Field : Types)
    {
        Packages.Add(Field->GetOutermost());
        const RedirectName Target(Field);
        if (Field->IsA<UClass>()) Visit(TEXT("Class"), FlagsType::Type_Class, Target);
        else if (Field->IsA<UEnum>()) Visit(TEXT("Enum"), FlagsType::Type_Enum, Target);
        else if (Field->IsA<UScriptStruct>()) Visit(TEXT("Struct"), FlagsType::Type_Struct, Target);
        else Visit(TEXT("Function"), FlagsType::Type_Function, Target);
        if (const auto* Struct = Cast<UStruct>(Field))
        {
            for (TFieldIterator<FProperty> It(Struct, EFieldIterationFlags::None); It; ++It)
                Visit(TEXT("Property"), FlagsType::Type_Property, RedirectName(It->GetPathName()));
            for (TFieldIterator<UFunction> It(Struct, EFieldIterationFlags::None); It; ++It)
            {
                Visit(TEXT("Function"), FlagsType::Type_Function, RedirectName(*It));
                for (TFieldIterator<FProperty> Param(*It, EFieldIterationFlags::None); Param; ++Param)
                    Visit(TEXT("Property"), FlagsType::Type_Property, RedirectName(Param->GetPathName()));
            }
        }
    }
    for (const UPackage* Package : Packages) Visit(TEXT("Package"), FlagsType::Type_Package, RedirectName(Package));
    for (TObjectIterator<UObject> It; It; ++It)
        if (Packages.Contains(It->GetOutermost()) && !It->IsA<UPackage>())
            Visit(TEXT("Object"), FlagsType::Type_Object, RedirectName(*It));
    TArray<FString> Ordered = Rows.Array();
    Ordered.Sort();
    for (const FString& Row : Ordered) Out += Row;
    UE_LOG(LogTemp, Display, TEXT("VerySL redirects: %d"), Ordered.Num());
}

struct FWireField
{
    FString Name;
    const TCHAR* Wire;
    uint8* Address;
    int32 Width;
    int32 Offset = INDEX_NONE;
};

bool NumericFields(const UScriptStruct* Struct, uint8* Data, const FString& Prefix, TArray<FWireField>& Result)
{
    for (TFieldIterator<FProperty> It(Struct, EFieldIterationFlags::IncludeSuper); It; ++It)
    {
        const FProperty* P = *It;
        if (P->ArrayDim != 1 || P->HasAnyPropertyFlags(CPF_Transient | CPF_SkipSerialization)) return false;
        const FString Name = Prefix + P->GetName();
        uint8* Address = P->ContainerPtrToValuePtr<uint8>(Data);
        if (const auto* Nested = CastField<FStructProperty>(P))
        {
            if (!NumericFields(Nested->Struct, Address, Name + TEXT("."), Result)) return false;
            continue;
        }
        if (const auto* Enum = CastField<FEnumProperty>(P)) P = Enum->GetUnderlyingProperty();
        const TCHAR* Wire = P->IsA<FDoubleProperty>() ? TEXT("f64") : P->IsA<FFloatProperty>() ? TEXT("f32") :
            P->IsA<FIntProperty>() ? TEXT("i32") : P->IsA<FUInt32Property>() ? TEXT("u32") :
            P->IsA<FInt64Property>() ? TEXT("i64") : P->IsA<FUInt64Property>() ? TEXT("u64") :
            P->IsA<FByteProperty>() || (P->IsA<FBoolProperty>() && P->GetSize() == 1) ? TEXT("u8") : nullptr;
        // Some built-in math structs expose unsigned native members as signed reflected properties.
        if (Struct->GetFName() == TEXT("Guid") || Struct->GetName().StartsWith(TEXT("Uint")))
        {
            if (P->IsA<FIntProperty>()) Wire = TEXT("u32");
            if (P->IsA<FInt64Property>()) Wire = TEXT("u64");
        }
        if (!Wire) return false;
        Result.Add(FWireField{Name, Wire, Address, P->GetSize()});
    }
    return true;
}

bool NativeLayout(FString& Out, UScriptStruct* Struct)
{
    if (!(Struct->StructFlags & STRUCT_SerializeNative)) return false;
    const FString Path = Struct->GetPathName();
    if (!Path.StartsWith(TEXT("/Script/CoreUObject.")) && Path != TEXT("/Script/Engine.RichCurveKey") &&
        Path != TEXT("/Script/Engine.SimpleCurveKey")) return false;
    FStructOnScope Instance(Struct);
    uint8* Data = Instance.GetStructMemory();
    TArray<FWireField> Fields;
    if (!NumericFields(Struct, Data, TEXT(""), Fields) || Fields.IsEmpty()) return false;
    auto Serialize = [&](TArray<uint8>& Bytes)
    {
        FMemoryWriter Writer(Bytes, true);
        Struct->SerializeItem(Writer, Data, nullptr);
        return !Writer.IsError();
    };
    for (const auto& Field : Fields) FMemory::Memzero(Field.Address, Field.Width);
    TArray<uint8> Baseline;
    if (!Serialize(Baseline)) return false;
    // Verify an independent contiguous byte range per scalar, including serializers that reorder fields.
    for (FWireField& Field : Fields)
    {
        for (int32 I = 0; I < Field.Width; ++I) Field.Address[I] = uint8(I + 1);
        TArray<uint8> Probe;
        if (!Serialize(Probe) || Probe.Num() != Baseline.Num()) return false;
        for (int32 I = 0; I < Probe.Num(); ++I)
        {
            if (Probe[I] == Baseline[I]) continue;
            if (Field.Offset == INDEX_NONE) Field.Offset = I;
            if (I - Field.Offset >= Field.Width) return false;
        }
        if (Field.Offset < 0 || Field.Offset + Field.Width > Probe.Num() ||
            FMemory::Memcmp(Probe.GetData() + Field.Offset, Field.Address, Field.Width) != 0) return false;
        FMemory::Memzero(Field.Address, Field.Width);
    }
    Fields.Sort([](const FWireField& A, const FWireField& B) { return A.Offset < B.Offset; });
    int32 Size = 0;
    for (const auto& Field : Fields)
    {
        if (Field.Offset != Size) return false;
        Size += Field.Width;
    }
    if (Size != Baseline.Num()) return false;
    Out += TEXT("\n    { Struct = ") + Quote(Path);
    Out.Appendf(TEXT(", Size = %d, Fields = ["), Size);
    for (const auto& Field : Fields)
    {
        Out += TEXT("\n        { Name = ") + Quote(Field.Name);
        Out.Appendf(TEXT(", Offset = %d, Width = %d, Wire = \"%s\" }"), Field.Offset, Field.Width, Field.Wire);
    }
    Out += TEXT("] }");
    return true;
}

void Record(FString& Out, const UField* Field)
{
    Out += TEXT("\n    { Path = ") + Quote(Field->GetPathName());
    if (const auto* Enum = Cast<UEnum>(Field))
    {
        Out += TEXT(", Kind = \"Enum\"");
        Metadata(Out, Enum);
        Out += TEXT(", Values = [");
        for (int32 I = 0; I < Enum->NumEnums(); ++I)
        {
            Out += TEXT("\n        { Name = ") + Quote(Enum->GetNameByIndex(I).ToString());
            Out += TEXT(", Value = ") + Quote(LexToString(Enum->GetValueByIndex(I)));
            if (Enum->HasMetaData(TEXT("Hidden"), I)) Out += TEXT(", Hidden = true");
            Out += TEXT(" }");
        }
        Out += TEXT("]");
    }
    else if (const auto* Signature = Cast<UFunction>(Field))
    {
        Out += TEXT(", Kind = \"Delegate\"");
        FunctionRecord(Out, Signature);
    }
    else
    {
        const auto* Struct = CastChecked<UStruct>(Field);
        const auto* Class = Cast<UClass>(Struct);
        Out += Class ? TEXT(", Kind = \"Class\"") : TEXT(", Kind = \"Struct\"");
        Out += TEXT(", Flags = ") + Flags(Class ? uint64(Class->GetClassFlags()) : uint64(CastChecked<UScriptStruct>(Struct)->StructFlags));
        if (Struct->GetSuperStruct()) Out += TEXT(", Super = ") + Quote(Struct->GetSuperStruct()->GetPathName());
        Metadata(Out, Struct);
        Fields(Out, Struct);
        if (Class)
        {
            Out += TEXT(", Interfaces = [");
            for (const auto& Impl : Class->Interfaces) if (Impl.Class) Out += TEXT("\n        ") + Quote(Impl.Class->GetPathName());
            Out += TEXT("], Functions = [");
            TArray<const UFunction*> Functions;
            for (TFieldIterator<UFunction> It(Class, EFieldIterationFlags::None); It; ++It) Functions.Add(*It);
            Functions.Sort([](const UFunction& A, const UFunction& B) { return A.GetFName().LexicalLess(B.GetFName()); });
            for (const UFunction* Fn : Functions)
            {
                Out += TEXT("\n        { Name = ") + Quote(Fn->GetName()) + TEXT(", Path = ") + Quote(Fn->GetPathName());
                if (Class->HasAnyClassFlags(CLASS_CompiledFromBlueprint) && Fn->HasAllFunctionFlags(FUNC_Delegate | FUNC_Public))
                {
                    FGuid Guid;
                    if (UBlueprint::GetGuidFromClassByFieldName<UFunction>(Class, Fn->GetFName(), Guid) && Guid.IsValid() &&
                        UBlueprint::GetFieldNameFromClassByGuid<UFunction>(Class, Guid) == Fn->GetFName())
                        Out += TEXT(", MemberGuid = ") + Quote(Guid.ToString(EGuidFormats::Digits));
                }
                FunctionRecord(Out, Fn);
                Out += TEXT(" }");
            }
            Out += TEXT("]");
        }
    }
    Out += TEXT(" }");
}

int32 SaveSnapshot(FString Output, const FString& Text)
{
    Output = FPaths::ConvertRelativePathToFull(Output);
    IFileManager& Files = IFileManager::Get();
    const FString Dir = FPaths::GetPath(Output);
    Files.MakeDirectory(*Dir, true);
    const FString Temp = FPaths::CreateTempFilename(*Dir, TEXT("vsl"));
    if (!FFileHelper::SaveStringToFile(Text, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) || !Files.Move(*Output, *Temp))
    {
        Files.Delete(*Temp);
        UE_LOG(LogTemp, Error, TEXT("Cannot write %s"), *Output);
        return 3;
    }
    return 0;
}

int32 GeneratedClasses(const FString& List, const FString& Output)
{
    TArray<FString> Paths;
    if (!FFileHelper::LoadFileToStringArray(Paths, *List) || Paths.IsEmpty()) return 1;
    TSet<FString> Seen;
    TArray<FString> Records;
    for (FString& Path : Paths)
    {
        Path.TrimStartAndEndInline();
        if (!FPackageName::IsValidObjectPath(Path) || !Path.EndsWith(TEXT("_C")) || Path.Contains(TEXT(":")) || Path.StartsWith(TEXT("/Script/")))
        {
            UE_LOG(LogTemp, Error, TEXT("Expected a mounted generated class path: %s"), *Path);
            return 1;
        }
        UClass* Class = LoadClass<UObject>(nullptr, *Path);
        if (!Class || !Cast<UBlueprintGeneratedClass>(Class) || !Class->GetPathName().Equals(Path, ESearchCase::CaseSensitive))
        {
            UE_LOG(LogTemp, Error, TEXT("Cannot resolve generated class %s"), *Path);
            return 2;
        }
        for (; Class && Cast<UBlueprintGeneratedClass>(Class); Class = Class->GetSuperClass())
        {
            if (Seen.Contains(Class->GetPathName())) break;
            if (Class->GetOuter() != Class->GetOutermost() || !Class->HasAnyFlags(RF_Public) || Class->HasAnyFlags(RF_Transient) ||
                Class->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_Native) || !Class->HasAnyClassFlags(CLASS_CompiledFromBlueprint)) return 2;
            Seen.Add(Class->GetPathName());
            Record(Records.AddDefaulted_GetRef(), Class);
            for (TFieldIterator<FStructProperty> It(Class, EFieldIterationFlags::None); It; ++It)
            {
                const UScriptStruct* Struct = It->Struct;
                if (!Struct || Struct->GetOuter() != Class || Seen.Contains(Struct->GetPathName())) continue;
                Seen.Add(Struct->GetPathName());
                Record(Records.AddDefaulted_GetRef(), Struct);
            }
        }
    }
    Records.Sort();
    FString Text = TEXT("package /ue/reflection\n\nSnapshot : /ue/bootstrap/reflection/UEReflection {\n  Version = 4\n  Engine = ");
    Text += Quote(FEngineVersion::Current().ToString()) + TEXT("\n  Types = [");
    for (const FString& Row : Records) Text += Row;
    Text += TEXT("\n  ]\n}\n");
    return SaveSnapshot(Output, Text);
}
}

UVerySLBootstrapCommandlet::UVerySLBootstrapCommandlet()
{
    IsClient = IsServer = false;
    IsEditor = LogToConsole = true;
}

int32 UVerySLBootstrapCommandlet::Main(const FString& Params)
{
    FString Output, Filter;
    if (!FParse::Value(*Params, TEXT("Out="), Output) || !Output.EndsWith(TEXT(".vsl")))
    {
        UE_LOG(LogTemp, Error, TEXT("Expected -Out=<file.vsl> [-Modules=CoreUObject+Engine | -GeneratedClasses=<list>]"));
        return 1;
    }
    FString List;
    if (FParse::Value(*Params, TEXT("GeneratedClasses="), List))
    {
        if (FParse::Value(*Params, TEXT("Modules="), Filter)) return 1;
        return GeneratedClasses(List, Output);
    }
    TArray<FString> Modules;
    if (FParse::Value(*Params, TEXT("Modules="), Filter))
    {
        Filter.ParseIntoArray(Modules, TEXT("+"), false);
        if (Modules.IsEmpty() || Modules.Contains(FString()))
        {
            UE_LOG(LogTemp, Error, TEXT("Expected module names separated by +"));
            return 1;
        }
    }
    TSet<FString> Seen;
    TArray<UField*> Types;
    for (TObjectIterator<UField> It; It; ++It)
    {
        UField* Field = *It;
        // Native reflection objects can carry RF_Transient. Filter by their owning script package.
        if (Field->HasAnyFlags(RF_ClassDefaultObject) || Field->GetOuter() != Field->GetOutermost()) continue;
        if (!Field->IsA<UClass>() && !Field->IsA<UScriptStruct>() && !Field->IsA<UEnum>() && !Field->IsA<UDelegateFunction>()) continue;
        FString Module = Field->GetOutermost()->GetName();
        if (!Module.RemoveFromStart(TEXT("/Script/")) || (Modules.Num() && !Modules.Contains(Module))) continue;
        Types.Add(Field);
        Seen.Add(Module);
    }
    for (const FString& Module : Modules)
    {
        if (!Seen.Contains(Module))
        {
            UE_LOG(LogTemp, Error, TEXT("No loaded reflected types for %s"), *Module);
            return 2;
        }
    }
    if (Types.IsEmpty()) return 2;
    Types.Sort([](const UField& A, const UField& B) { return A.GetPathName() < B.GetPathName(); });
    FString Text = TEXT("package /ue/reflection\n\nSnapshot : /ue/bootstrap/reflection/UEReflection {\n  Version = 4\n  Engine = ");
    Text += Quote(FEngineVersion::Current().ToString()) + TEXT("\n  Types = [");
    for (const UField* Type : Types) Record(Text, Type);
    Text += TEXT("\n  ]\n  Defaults = [");
    const bool bIncludeConfig = FParse::Param(*Params, TEXT("IncludeConfig"));
    int32 ClassCount = 0, SubobjectCount = 0;
    for (const UField* Type : Types)
    {
        const UClass* Class = Cast<UClass>(Type);
        if (!Class) continue;
        UObject* CDO = Class->GetDefaultObject();
        if (!CDO)
        {
            UE_LOG(LogTemp, Error, TEXT("No CDO for %s"), *Class->GetPathName());
            return 4;
        }
        ObjectDefaults(Text, CDO, bIncludeConfig);
        ++ClassCount;
        TArray<UObject*> Subobjects;
        CDO->GetDefaultSubobjects(Subobjects);
        Subobjects.Sort([](const UObject& A, const UObject& B) { return A.GetPathName() < B.GetPathName(); });
        for (UObject* Subobject : Subobjects) ObjectDefaults(Text, Subobject, bIncludeConfig);
        SubobjectCount += Subobjects.Num();
    }
    UE_LOG(LogTemp, Display, TEXT("VerySL defaults: %d CDOs, %d default subobjects"), ClassCount, SubobjectCount);
    Text += TEXT("\n  ]\n  StructDefaults = [");
    for (const UField* Type : Types)
        if (const auto* Struct = Cast<UScriptStruct>(Type)) StructDefaults(Text, Struct, bIncludeConfig);
    Text += TEXT("\n  ]\n  MaterialPins = [");
    for (const UField* Type : Types)
    {
        const UClass* Class = Cast<UClass>(Type);
        if (Class && Class->IsChildOf(UMaterialExpression::StaticClass()) &&
            !MaterialPins(Text, Class->GetDefaultObject<UMaterialExpression>())) return 4;
    }
    Text += TEXT("\n  ]\n  MaterialAttributes = [");
    if (Seen.Contains(TEXT("Engine"))) MaterialAttributes(Text);
    Text += TEXT("\n  ]\n  PanelSlots = [");
    for (const UField* Type : Types)
    {
        const UClass* Class = Cast<UClass>(Type);
        if (!Class || Class->HasAnyClassFlags(CLASS_Abstract) || !Class->IsChildOf(UPanelWidget::StaticClass())) continue;
        if (const UClass* Slot = Class->GetDefaultObject<UPanelWidget>()->GetSlotClass())
            Text += TEXT("\n    { Panel = ") + Quote(Class->GetPathName()) + TEXT(", Slot = ") + Quote(Slot->GetPathName()) + TEXT(" }");
    }
    Text += TEXT("\n  ]\n  Redirects = [");
    Redirects(Text, Types);
    Text += TEXT("\n  ]\n  NativeLayouts = [");
    int32 LayoutCount = 0;
    for (UField* Type : Types)
        if (auto* Struct = Cast<UScriptStruct>(Type); Struct && NativeLayout(Text, Struct)) ++LayoutCount;
    UE_LOG(LogTemp, Display, TEXT("VerySL native layouts: %d"), LayoutCount);
    Text += TEXT("\n  ]");
    if (!VerySLCollectBootstrapDomains(Text, {Types, Seen, FParse::Param(*Params, TEXT("ProbeK2")), bIncludeConfig})) return 4;
    Text += TEXT("\n}\n");
    if (int32 Code = SaveSnapshot(Output, Text)) return Code;
    UE_LOG(LogTemp, Display, TEXT("VerySL bootstrap: %d types in %d modules -> %s"), Types.Num(), Seen.Num(), *Output);
    return 0;
}
