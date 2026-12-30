#include "VerySLApply.h"

#include "Engine/Texture.h"
#include "MaterialEditingLibrary.h"
#include "MaterialExpressionIO.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialParameters.h"
#include "Misc/PackageName.h"

#include <cerrno>
#include <cstdlib>

namespace VerySLApply
{
namespace
{
bool MaterialError(FString& Error, const TCHAR* Message)
{
    Error = Message;
    return false;
}

UClass* ExpressionClass(const FString& Name)
{
    static const TCHAR* const Allowed[] = {
        TEXT("Constant"), TEXT("Constant2Vector"), TEXT("Constant3Vector"), TEXT("Constant4Vector"),
        TEXT("Add"), TEXT("Subtract"), TEXT("Multiply"), TEXT("Divide"), TEXT("Power"),
        TEXT("LinearInterpolate"), TEXT("Clamp"), TEXT("OneMinus"), TEXT("ComponentMask"), TEXT("AppendVector"),
        TEXT("ScalarParameter"), TEXT("VectorParameter"), TEXT("TextureCoordinate"), TEXT("TextureObject"),
        TEXT("TextureObjectParameter"), TEXT("TextureSample"), TEXT("TextureSampleParameter2D")
    };
    for (const TCHAR* ShortName : Allowed)
    {
        const FString ClassName = FString(TEXT("MaterialExpression")) + ShortName;
        const FString Path = TEXT("/Script/Engine.") + ClassName;
        if (Name.Equals(ShortName) || Name.Equals(ClassName) || Name.Equals(Path))
            return FindObject<UClass>(nullptr, *Path);
    }
    return nullptr;
}

bool ParseIndex(const FString& Text, int32& Result)
{
    TCHAR* End = nullptr;
    const int64 Value = FCString::Strtoi64(*Text, &End, 10);
    if (End == *Text || *End || Value < MIN_int32 || Value > MAX_int32) return false;
    Result = static_cast<int32>(Value);
    return true;
}

bool ApplyExpression(FContext& Context, UMaterial& Material, const FStep& Step, FString& Error)
{
    UClass* Class = ExpressionClass(Step.Get(TEXT("Class")));
    if (!Class) return MaterialError(Error, TEXT("Unsupported material expression class"));
    FGuid Guid;
    if (!FGuid::Parse(Step.Get(TEXT("Guid")), Guid) || !Guid.IsValid())
        return MaterialError(Error, TEXT("Expression requires a nonzero Guid"));

    UMaterialExpression* Node = nullptr;
    for (UMaterialExpression* Candidate : Material.GetExpressions())
    {
        if (!Candidate || Candidate->MaterialExpressionGuid != Guid) continue;
        if (Node || Candidate->GetClass() != Class)
            return MaterialError(Error, TEXT("Expression Guid is ambiguous or belongs to another class"));
        Node = Candidate;
    }
    int32 X = Node ? Node->MaterialExpressionEditorX : 0;
    int32 Y = Node ? Node->MaterialExpressionEditorY : 0;
    if ((Step.Fields.Contains(TEXT("X")) && !ParseIndex(Step.Get(TEXT("X")), X)) ||
        (Step.Fields.Contains(TEXT("Y")) && !ParseIndex(Step.Get(TEXT("Y")), Y)))
        return MaterialError(Error, TEXT("Expression X and Y must be int32"));

    if (!Node)
    {
        if (Context.bVerify) return MaterialError(Error, TEXT("Missing material expression"));
        Node = UMaterialEditingLibrary::CreateMaterialExpression(&Material, Class, X, Y);
        if (!Node) return MaterialError(Error, TEXT("Failed to create material expression"));
        Node->MaterialExpressionGuid = Guid;
    }
    else if (Node->MaterialExpressionEditorX != X || Node->MaterialExpressionEditorY != Y)
    {
        if (Context.bVerify) return MaterialError(Error, TEXT("Material expression position mismatch"));
        Node->MaterialExpressionEditorX = X;
        Node->MaterialExpressionEditorY = Y;
    }
    return Context.Bind(Step.Id, Node, Error);
}

int32 OutputIndex(UMaterialExpression& From, const FString& Name)
{
    const auto& Outputs = From.GetOutputs();
    int32 Index = 0;
    if (Name.IsEmpty() || ParseIndex(Name, Index)) return Outputs.IsValidIndex(Index) ? Index : INDEX_NONE;
    return Outputs.IndexOfByPredicate([&](const FExpressionOutput& Output)
    {
        if (!Output.OutputName.IsNone()) return Name.Equals(Output.OutputName.ToString());
        FString Channels;
        if (Output.MaskR) Channels += TEXT("R");
        if (Output.MaskG) Channels += TEXT("G");
        if (Output.MaskB) Channels += TEXT("B");
        if (Output.MaskA) Channels += TEXT("A");
        return Name.Equals(Channels);
    });
}

FExpressionInput* MaterialInput(UMaterial& Material, UMaterialExpression* To, const FString& Name)
{
    if (Name.IsEmpty()) return nullptr;
    if (To)
    {
        for (FExpressionInputIterator It(To); It; ++It)
            if (Name.Equals(To->GetInputName(It.Index).ToString())) return It.Input;
        return nullptr;
    }
    const int64 Property = StaticEnum<EMaterialProperty>()->GetValueByNameString(
        TEXT("MP_") + Name, EGetByNameFlags::CaseSensitive);
    return Property >= 0 && Property < MP_MAX
        ? Material.GetExpressionInputForProperty(static_cast<EMaterialProperty>(Property)) : nullptr;
}

bool DependsOnExpression(UMaterialExpression* From, UMaterialExpression* To)
{
    TArray<UMaterialExpression*> Pending{From};
    TSet<UMaterialExpression*> Seen;
    while (!Pending.IsEmpty())
    {
        UMaterialExpression* Current = Pending.Pop();
        if (Current == To) return true;
        if (Seen.Contains(Current)) continue;
        Seen.Add(Current);
        for (FExpressionInputIterator It(Current); It; ++It)
            if (It->Expression) Pending.Add(It->Expression);
    }
    return false;
}

bool ApplyConnection(FContext& Context, UMaterial& Material, const FStep& Step, FString& Error)
{
    const FString& Target = Step.Get(TEXT("To"));
    auto* From = Cast<UMaterialExpression>(Context.Find(Step.Get(TEXT("From"))));
    auto* To = Target.IsEmpty() ? nullptr : Cast<UMaterialExpression>(Context.Find(Target));
    if (!From || From->GetOuter() != &Material || (!Target.IsEmpty() && (!To || To->GetOuter() != &Material)))
        return MaterialError(Error, TEXT("Connect requires bound expressions in this material"));
    FExpressionInput* Input = MaterialInput(Material, To, Step.Get(TEXT("Input")));
    const int32 Index = OutputIndex(*From, Step.Get(TEXT("Output")));
    if (!Input || Index == INDEX_NONE) return MaterialError(Error, TEXT("Unknown material input or output"));
    if (To && DependsOnExpression(From, To)) return MaterialError(Error, TEXT("Material expression cycle"));
    auto Matches = [Input](UMaterialExpression* Expr, int32 Pin)
    {
        const FExpressionOutput& Output = Expr->GetOutputs()[Pin];
        return Input->Expression == Expr && Input->OutputIndex == Pin && Input->Mask == Output.Mask &&
            Input->MaskR == Output.MaskR && Input->MaskG == Output.MaskG && Input->MaskB == Output.MaskB && Input->MaskA == Output.MaskA;
    };
    const bool bReplace = Step.Kind.Equals(TEXT("Reconnect"));
    if (bReplace)
    {
        auto* Previous = Cast<UMaterialExpression>(Context.Find(Step.Get(TEXT("Previous"))));
        if (!Previous || Previous->GetOuter() != &Material) return MaterialError(Error, TEXT("Unbound previous material expression"));
        const int32 OldIndex = OutputIndex(*Previous, Step.Get(TEXT("PreviousOutput")));
        if (OldIndex == INDEX_NONE || (!Matches(From, Index) && !Matches(Previous, OldIndex)))
            return MaterialError(Error, TEXT("Unexpected previous material connection"));
    }
    if (!Matches(From, Index) && !Context.bVerify && (!Input->Expression || bReplace))
    {
        if (To) To->Modify();
        else Material.Modify();
        From->ConnectExpression(Input, Index);
    }
    return Matches(From, Index) || MaterialError(Error, TEXT("Material connection missing or conflicting"));
}

template <typename T>
T* LoadMaterialReference(const FString& Path)
{
    if (!FPackageName::IsValidObjectPath(Path)) return nullptr;
    T* Object = LoadObject<T>(nullptr, *Path);
    return Object && Object->IsAsset() && !Object->HasAnyFlags(RF_Transient) ? Object : nullptr;
}

bool ApplyParent(UMaterialInstanceConstant& Instance, const FStep& Step, bool bVerify, FString& Error)
{
    auto* Parent = LoadMaterialReference<UMaterialInterface>(Step.Get(TEXT("Path")));
    UMaterialInterface* Ancestor = Parent;
    TSet<UMaterialInterface*> Seen;
    while (auto* Current = Cast<UMaterialInstanceConstant>(Ancestor))
    {
        if (Current == &Instance || Seen.Contains(Current)) return MaterialError(Error, TEXT("Material parent cycle"));
        Seen.Add(Current);
        Ancestor = Current->Parent;
    }
    if (!Cast<UMaterial>(Ancestor)) return MaterialError(Error, TEXT("Invalid material parent chain"));
    if (!bVerify && Instance.Parent != Parent) Instance.SetParentEditorOnly(Parent);
    return Instance.Parent == Parent || MaterialError(Error, TEXT("Material parent mismatch"));
}

bool ParseScalar(const FString& Text, float& Value)
{
    const auto Bytes = StringCast<ANSICHAR>(*Text);
    char* End = nullptr;
    errno = 0;
    Value = std::strtof(Bytes.Get(), &End);
    return errno != ERANGE && End != Bytes.Get() && End == Bytes.Get() + Bytes.Length() && FMath::IsFinite(Value);
}

bool ParseVector(FString Text, FLinearColor& Color)
{
    if (!Text.RemoveFromStart(TEXT("(")) || !Text.RemoveFromEnd(TEXT(")"))) return false;
    TArray<FString> Parts;
    if (Text.ParseIntoArray(Parts, TEXT(","), false) != 4) return false;
    for (int32 I = 0; I < 4; ++I)
    {
        FString Part = Parts[I].TrimStartAndEnd();
        if (!Part.RemoveFromStart(FString::Printf(TEXT("%c="), TEXT("RGBA")[I]), ESearchCase::CaseSensitive) ||
            !ParseScalar(Part, Color.Component(I))) return false;
    }
    return true;
}

bool ApplyParameter(UMaterialInstanceConstant& Instance, const FStep& Step, bool bVerify, FString& Error)
{
    const FString& Name = Step.Get(TEXT("Name"));
    const FString& Type = Step.Get(TEXT("Type"));
    const FString& Text = Step.Get(TEXT("Value"));
    if (!Instance.Parent || Name.IsEmpty() || Name.Len() >= NAME_SIZE || FName(*Name).IsNone())
        return MaterialError(Error, TEXT("Parameter requires a parent and a valid Name"));
    const FMaterialParameterInfo Info{FName(*Name)};
    FMaterialParameterValue Value;
    if (Type.Equals(TEXT("Scalar")))
    {
        float Scalar;
        if (!ParseScalar(Text, Scalar)) return MaterialError(Error, TEXT("Invalid scalar parameter"));
        Value = Scalar;
    }
    else if (Type.Equals(TEXT("Vector")))
    {
        FLinearColor Color;
        if (!ParseVector(Text, Color)) return MaterialError(Error, TEXT("Expected (R=...,G=...,B=...,A=...)"));
        Value = Color;
    }
    else if (Type.Equals(TEXT("Texture")))
    {
        auto* Texture = LoadMaterialReference<UTexture>(Text);
        if (!Texture) return MaterialError(Error, TEXT("Invalid texture asset"));
        Value = Texture;
    }
    else return MaterialError(Error, TEXT("Unsupported material parameter type"));

    FMaterialParameterMetadata Parent;
    if (!Instance.Parent->GetParameterValue(Value.Type, Info, Parent))
        return MaterialError(Error, TEXT("Parent has no matching material parameter of this type"));
    if (Value.Type == EMaterialParameterType::Texture && Parent.Value.Texture &&
        Parent.Value.Texture->GetMaterialType() != Value.Texture->GetMaterialType())
        return MaterialError(Error, TEXT("Texture type differs from parent parameter"));
    if (!bVerify)
    {
        if (Value.Type == EMaterialParameterType::Scalar) Instance.SetScalarParameterValueEditorOnly(Info, Value.AsScalar());
        else if (Value.Type == EMaterialParameterType::Vector) Instance.SetVectorParameterValueEditorOnly(Info, Value.AsLinearColor());
        else Instance.SetTextureParameterValueEditorOnly(Info, Value.Texture);
    }
    FMaterialParameterMetadata Actual;
    if (!Instance.GetParameterValue(Value.Type, Info, Actual) || !Actual.bOverride || Actual.Value != Value)
        return MaterialError(Error, TEXT("Material parameter override missing or different"));
    return true;
}
}

bool MaterialStep(FContext& Context, const FStep& Step, FString& Error)
{
    if (auto* Material = Cast<UMaterial>(Context.Asset))
    {
        if (Step.Kind.Equals(TEXT("Expression"))) return ApplyExpression(Context, *Material, Step, Error);
        if (Step.Kind.Equals(TEXT("Connect")) || Step.Kind.Equals(TEXT("Reconnect"))) return ApplyConnection(Context, *Material, Step, Error);
    }
    if (auto* Instance = Cast<UMaterialInstanceConstant>(Context.Asset))
    {
        if (Step.Kind.Equals(TEXT("Parent"))) return ApplyParent(*Instance, Step, Context.bVerify, Error);
        if (Step.Kind.Equals(TEXT("Parameter"))) return ApplyParameter(*Instance, Step, Context.bVerify, Error);
    }
    return MaterialError(Error, TEXT("Unsupported step for this material asset"));
}
}
