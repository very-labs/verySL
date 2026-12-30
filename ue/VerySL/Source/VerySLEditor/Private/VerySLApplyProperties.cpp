#include "VerySLApply.h"

#include "Components/ActorComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/DataTable.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "Internationalization/StringTable.h"
#include "Internationalization/StringTableCore.h"
#include "Materials/MaterialInstance.h"
#include "Misc/PackageName.h"
#include "Misc/StringOutputDevice.h"
#include "UObject/EnumProperty.h"
#include "UObject/StructOnScope.h"
#include "UObject/TextProperty.h"
#include "UObject/UnrealType.h"

namespace VerySLApply
{
namespace
{
bool PropertyError(FString& Error, FString Message)
{
    Error = MoveTemp(Message);
    return false;
}

bool IsEditableField(const FProperty* Field)
{
    return Field && Field->HasAnyPropertyFlags(CPF_Edit) &&
        !Field->HasAnyPropertyFlags(CPF_EditConst | CPF_Transient | CPF_Deprecated | CPF_SkipSerialization);
}

bool ReadUnsigned(const TCHAR* Start, const TCHAR* End, uint64& Result)
{
    Result = 0;
    if (Start == End) return false;
    for (; Start != End; ++Start)
    {
        if (*Start < '0' || *Start > '9') return false;
        const uint64 Digit = *Start - '0';
        if (Result > (MAX_uint64 - Digit) / 10) return false;
        Result = Result * 10 + Digit;
    }
    return true;
}

struct FPropertyCopy
{
    FProperty* Field;
    void* Data;

    explicit FPropertyCopy(FProperty* InField)
        : Field(InField), Data(Field->AllocateAndInitializeValue()) {}
    FPropertyCopy(const FPropertyCopy&) = delete;
    FPropertyCopy& operator=(const FPropertyCopy&) = delete;
    ~FPropertyCopy() { Field->DestroyAndFreeValue(Data); }
};

struct FPropertyInput
{
    const TCHAR* Cursor;
    UObject* Owner;
    int32 Depth = 0;

    bool Take(TCHAR Token)
    {
        while (FChar::IsWhitespace(*Cursor)) ++Cursor;
        if (*Cursor != Token) return false;
        ++Cursor;
        while (FChar::IsWhitespace(*Cursor)) ++Cursor;
        return true;
    }

    template<class T>
    bool List(T ReadItem)
    {
        if (!Take('(')) return false;
        if (Take(')')) return true;
        do
        {
            if (!ReadItem()) return false;
        } while (Take(','));
        return Take(')');
    }

    bool Structure(const UScriptStruct* Type, void* Data)
    {
        TSet<FProperty*> Seen;
        return List([&]()
        {
            FString Key;
            Cursor = FPropertyHelpers::ReadToken(Cursor, Key);
            if (!Cursor || Key.IsEmpty() || Key.Len() >= NAME_SIZE || !Take('=')) return false;
            const FName Name(*Key);
            FProperty* Member = Type->FindPropertyByName(Name);
            if (!Member) Member = Type->CustomFindProperty(Name);
            if (!IsEditableField(Member) || Member->ArrayDim != 1 || Seen.Contains(Member)) return false;
            Seen.Add(Member);
            return Value(Member, Member->ContainerPtrToValuePtr<void>(Data));
        });
    }

    bool CheckFloat(const FNumericProperty* Number, void* Data, const TCHAR* Start)
    {
        FString Mantissa(static_cast<int32>(Cursor - Start), Start);
        const bool HasSuffix = Mantissa.RemoveFromEnd(TEXT("f"));
        if (!Mantissa.IsNumeric()) return false;
        bool HasDigit = false, Nonzero = false;
        for (TCHAR C : Mantissa)
        {
            HasDigit |= FChar::IsDigit(C);
            Nonzero |= C >= '1' && C <= '9';
        }
        if (!HasDigit) return false;
        if (!HasSuffix && (*Cursor == 'e' || *Cursor == 'E'))
        {
            ++Cursor;
            if (*Cursor == '+' || *Cursor == '-') ++Cursor;
            if (!FChar::IsDigit(*Cursor)) return false;
            while (FChar::IsDigit(*Cursor)) ++Cursor;
            if (*Cursor == 'f' || *Cursor == 'F') ++Cursor;
            Number->SetFloatingPointPropertyValue(Data, FCString::Atod(Start));
        }
        const double Stored = Number->GetFloatingPointPropertyValue(Data);
        return FMath::IsFinite(Stored) && (!Nonzero || Stored != 0);
    }

    bool Value(FProperty* Field, void* Data, int32 Flags = PPF_Delimited)
    {
        if (Depth >= 64 || Field->HasAnyPropertyFlags(CPF_ContainsInstancedReference | CPF_InstancedReference)) return false;
        TGuardValue<int32> Guard(Depth, Depth + 1);
        if (const auto* Struct = CastField<FStructProperty>(Field))
            return Structure(Struct->Struct, Data);
        if (Field->IsA<FArrayProperty>() || Field->IsA<FMapProperty>() || Field->IsA<FSetProperty>())
        {
            TArray<const FStructProperty*> Visited;
            if (Field->ContainsObjectReference(Visited, EPropertyObjectReferenceType_Any)) return false;
        }
        if (const auto* Array = CastField<FArrayProperty>(Field))
        {
            FScriptArrayHelper Items(Array, Data);
            Items.EmptyValues();
            return List([&]() { return Value(Array->Inner, Items.GetRawPtr(Items.AddValue())); });
        }
        if (const auto* Set = CastField<FSetProperty>(Field))
        {
            FScriptSetHelper Items(Set, Data);
            Items.EmptyElements();
            return List([&]()
            {
                FPropertyCopy Item(Set->ElementProp);
                if (!Value(Item.Field, Item.Data)) return false;
                const int32 Before = Items.Num();
                Items.AddElement(Item.Data);
                return Items.Num() > Before;
            });
        }
        if (const auto* Map = CastField<FMapProperty>(Field))
        {
            FScriptMapHelper Items(Map, Data);
            Items.EmptyValues();
            return List([&]()
            {
                FPropertyCopy Key(Map->KeyProp), Item(Map->ValueProp);
                if (!Take('(') || !Value(Key.Field, Key.Data) || !Take(',') ||
                    !Value(Item.Field, Item.Data) || !Take(')')) return false;
                const int32 Before = Items.Num();
                Items.AddPair(Key.Data, Item.Data);
                return Items.Num() > Before;
            });
        }
        const auto* Number = CastField<FNumericProperty>(Field);
        if (!Number && !Field->IsA<FBoolProperty>() && !Field->IsA<FEnumProperty>() &&
            !Field->IsA<FStrProperty>() && !Field->IsA<FNameProperty>() && !Field->IsA<FTextProperty>()) return false;
        if (Flags == PPF_Delimited && (!*Cursor || *Cursor == ',' || *Cursor == ')')) return false;
        if (Field->IsA<FNameProperty>())
        {
            FString Token;
            if (Flags == PPF_Delimited)
            {
                if (!FPropertyHelpers::ReadToken(Cursor, Token, true) || Token.Len() >= NAME_SIZE) return false;
            }
            else if (FCString::Strlen(Cursor) >= NAME_SIZE) return false;
        }
        FStringOutputDevice Problems;
        const TCHAR* Start = Cursor;
        Cursor = Field->ImportText_Direct(Start, Data, Owner, Flags, &Problems);
        if (!Cursor || !Problems.IsEmpty() || (Cursor == Start && !Field->IsA<FStrProperty>())) return false;
        if (Number && !Number->IsEnum())
        {
            if (Number->IsFloatingPoint()) return CheckFloat(Number, Data, Start);
            uint64 Magnitude;
            const bool Negative = *Start == '-';
            if (!ReadUnsigned(Start + (Negative || *Start == '+'), Cursor, Magnitude)) return false;
            if (!Negative) return (Magnitude <= MAX_int64 || Field->IsA<FUInt64Property>()) &&
                Number->CanHoldValue(Magnitude) && Number->GetUnsignedIntPropertyValue(Data) == Magnitude;
            if (Field->IsA<FUInt64Property>()) return false;
            if (Magnitude > uint64(MAX_int64) + 1) return false;
            return Number->CanHoldValue(Magnitude > MAX_int64 ? MIN_int64 : -int64(Magnitude));
        }
        return true;
    }
};

bool TableStep(FContext& Context, const FStep& Step, FString& Error)
{
    UDataTable* Table = Cast<UDataTable>(Context.Asset);
    const FString& Text = Step.Get(TEXT("Name"));
    if (!Table || !Table->GetRowStruct() || Text.IsEmpty() || Text.Len() >= NAME_SIZE || FName(*Text).IsNone())
        return PropertyError(Error, TEXT("Expected a data table with a row type and a valid row name"));
    const FName Name(*Text);
    const uint8* Existing = Table->FindRowUnchecked(Name);
    if (Step.Kind == TEXT("RemoveRow"))
    {
        if (!Context.bVerify && !Existing) return PropertyError(Error, TEXT("Missing row: ") + Text);
        if (!Context.bVerify && Existing)
        {
            Table->Modify();
            Table->RemoveRow(Name);
        }
        return !Table->FindRowUnchecked(Name) || PropertyError(Error, TEXT("Row still exists: ") + Text);
    }
    const UScriptStruct* Type = Table->GetRowStruct();
    FStructOnScope Expected(Type);
    uint8* Data = Expected.GetStructMemory();
    if (Existing) Type->CopyScriptStruct(Data, Existing);
    FPropertyInput Input{*Step.Get(TEXT("Value")), Table};
    if (!Input.Structure(Type, Data) || *Input.Cursor)
        return PropertyError(Error, TEXT("Invalid row fields or values: ") + Text);
    if (Existing && Type->CompareScriptStruct(Existing, Data, PPF_None)) return true;
    if (Context.bVerify) return PropertyError(Error, TEXT("Missing or different row: ") + Text);
    Table->Modify();
    Table->AddRow(Name, Data, Type);
    return true;
}

bool StringStep(FContext& Context, const FStep& Step, FString& Error)
{
    UStringTable* Asset = Cast<UStringTable>(Context.Asset);
    const FTextKey Key(Step.Get(TEXT("Key")));
    if (!Asset || Key.IsEmpty()) return PropertyError(Error, TEXT("Expected a string table and nonempty key"));
    const auto Table = Asset->GetMutableStringTable();
    const auto Entry = Table->FindEntry(Key);
    if (Step.Kind == TEXT("RemoveString"))
    {
        if (Context.bVerify) return !Entry || PropertyError(Error, TEXT("String key still present"));
        if (!Entry) return PropertyError(Error, TEXT("Missing string key"));
        Asset->Modify();
        Table->RemoveSourceString(Key);
        return true;
    }
    const auto& Value = Step.Get(TEXT("Value"));
    const auto& Notes = !Entry || Step.Fields.Contains(TEXT("Notes")) ? Step.Get(TEXT("Notes")) : Entry->GetDevNotes();
    if (Entry && Entry->GetSourceString().Equals(Value) && Entry->GetDevNotes().Equals(Notes)) return true;
    if (Context.bVerify) return PropertyError(Error, TEXT("Mismatched string table entry: ") + Step.Get(TEXT("Key")));
    Asset->Modify();
    Table->SetSourceString(Key, Value, Notes);
    return true;
}

bool SetReference(const FStep& Step, FObjectProperty* Field, void* Data, FString& Error)
{
    const FString& Path = Step.Get(TEXT("Path"));
    if (Field->HasAnyPropertyFlags(CPF_InstancedReference | CPF_PersistentInstance))
        return PropertyError(Error, TEXT("Instanced fields require Subobject"));
    UObject* Object = nullptr;
    if (Path.Equals(TEXT("None"), ESearchCase::CaseSensitive))
    {
        if (Field->HasAnyPropertyFlags(CPF_NonNullable | CPF_NoClear))
            return PropertyError(Error, TEXT("Field cannot be cleared"));
    }
    else
    {
        if (!FPackageName::IsValidObjectPath(Path)) return PropertyError(Error, TEXT("Invalid object path: ") + Path);
        Object = LoadObject<UObject>(nullptr, *Path);
        const auto* ClassField = CastField<FClassProperty>(Field);
        if (!IsValid(Object) || !Object->IsA(Field->PropertyClass) || Object->HasAnyFlags(RF_Transient) ||
            (ClassField && !CastChecked<UClass>(Object)->IsChildOf(ClassField->MetaClass)))
            return PropertyError(Error, TEXT("Missing or incompatible reference: ") + Path);
    }
    Field->SetObjectPropertyValue(Data, Object);
    return true;
}

bool BindSubobject(FContext& Context, const FStep& Step, UObject* Outer, FObjectProperty* Field, void* Data, FString& Error)
{
    const FString& Text = Step.Get(TEXT("Name"));
    const FString& Path = Step.Get(TEXT("Class"));
    if (!Field->HasAnyPropertyFlags(CPF_InstancedReference) || Field->IsA<FClassProperty>() ||
        Text.IsEmpty() || Text.Len() >= NAME_SIZE || !FName::IsValidXName(Text, INVALID_OBJECTNAME_CHARACTERS) ||
        FName(*Text).IsNone() || !FPackageName::IsValidObjectPath(Path) || Outer->IsA<UClass>())
        return PropertyError(Error, TEXT("Invalid instanced field, outer, class path or subobject name"));
    UClass* Type = LoadClass<UObject>(nullptr, *Path);
    if (!Type || !Type->IsChildOf(Field->PropertyClass) || !Type->ClassWithin || !Outer->IsA(Type->ClassWithin.Get()) ||
        !Type->HasAnyClassFlags(CLASS_EditInlineNew) || Type->IsChildOf<AActor>() || Type->IsChildOf<UActorComponent>() ||
        Type->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Transient))
        return PropertyError(Error, TEXT("Invalid inline class for this field or outer: ") + Path);
    const FName Name(*Text);
    UObject* Current = Field->GetObjectPropertyValue(Data);
    if (IsValid(Current) && Current->GetOuter() == Outer && Current->GetFName() == Name && Current->GetClass() == Type)
        return Context.Bind(Step.Id, Current, Error);
    if (Context.bVerify || (Current && !Current->HasAnyFlags(RF_DefaultSubObject)) || FindObjectFast<UObject>(Outer, Name))
        return PropertyError(Error, TEXT("Missing or conflicting subobject: ") + Text);
    UObject* Object = NewObject<UObject>(Outer, Type, Name, RF_Transactional);
    if (!Context.Bind(Step.Id, Object, Error)) return false;
    Field->SetObjectPropertyValue(Data, Object);
    return true;
}
}

bool PropertyStep(FContext& Context, const FStep& Step, FString& Error)
{
    if (Step.Kind == TEXT("Row") || Step.Kind == TEXT("RemoveRow")) return TableStep(Context, Step, Error);
    if (Step.Kind == TEXT("StringEntry") || Step.Kind == TEXT("RemoveString")) return StringStep(Context, Step, Error);
    UObject* Target = Context.Find(Step.Get(TEXT("Target")));
    const FString& Name = Step.Get(TEXT("Field"));
    if (!IsValid(Target) || Name.IsEmpty() || Name.Len() >= NAME_SIZE)
        return PropertyError(Error, TEXT("Invalid property target or field: ") + Name);
    FProperty* Field = Target->GetClass()->FindPropertyByName(FName(*Name));
    if (Target->IsA<UMaterialInstance>() && Name == TEXT("Parent"))
        return PropertyError(Error, TEXT("Use the validated material Parent step"));
    if (!IsEditableField(Field) || Field->HasAnyPropertyFlags(Target->IsTemplate() ? CPF_DisableEditOnTemplate : CPF_DisableEditOnInstance))
        return PropertyError(Error, TEXT("Unknown or non-editable field: ") + Name);

    FPropertyCopy Expected(Field);
    Field->GetValue_InContainer(Target, Expected.Data);
    void* Data = Expected.Data;
    FProperty* Item = Field;
    int32 StaticIndex = 0;
    if (const FString* IndexText = Step.Fields.Find(TEXT("Index")))
    {
        uint64 Parsed;
        if (!ReadUnsigned(**IndexText, **IndexText + IndexText->Len(), Parsed) || Parsed > MAX_int32)
            return PropertyError(Error, TEXT("Invalid array index: ") + *IndexText);
        const int32 Index = static_cast<int32>(Parsed);
        if (auto* Array = CastField<FArrayProperty>(Field))
        {
            FScriptArrayHelper Items(Array, Data);
            if (!Items.IsValidIndex(Index)) return PropertyError(Error, TEXT("Array index out of range: ") + Name);
            Item = Array->Inner;
            Data = Items.GetRawPtr(Index);
        }
        else
        {
            if (Field->ArrayDim <= 1 || Index >= Field->ArrayDim)
                return PropertyError(Error, TEXT("Not an array or index out of range: ") + Name);
            StaticIndex = Index;
            Data = static_cast<uint8*>(Data) + Index * Field->GetElementSize();
        }
    }
    else if (Field->ArrayDim != 1) return PropertyError(Error, TEXT("Fixed array requires Index: ") + Name);

    if (Step.Kind == TEXT("Set"))
    {
        FPropertyInput Input{*Step.Get(TEXT("Value")), Target};
        if (!Step.Fields.Contains(TEXT("Value")) || !Input.Value(Item, Data, PPF_None) || *Input.Cursor)
            return PropertyError(Error, TEXT("Invalid or unsupported value for field: ") + Name);
    }
    else if (auto* Object = CastField<FObjectProperty>(Item))
    {
        if (Step.Kind == TEXT("Reference"))
        {
            if (!SetReference(Step, Object, Data, Error)) return false;
        }
        else if (Step.Kind == TEXT("Subobject") && Item == Field && Field->ArrayDim == 1)
        {
            if (!BindSubobject(Context, Step, Target, Object, Data, Error)) return false;
        }
        else return PropertyError(Error, TEXT("Unsupported object operation: ") + Step.Kind);
    }
    else return PropertyError(Error, TEXT("Expected a strong object field: ") + Name);

    const void* Actual = Field->ContainerPtrToValuePtr<void>(Target, StaticIndex);
    const void* Wanted = static_cast<uint8*>(Expected.Data) + StaticIndex * Field->GetElementSize();
    if (Field->Identical(Actual, Wanted, PPF_None)) return true;
    if (Context.bVerify) return PropertyError(Error, TEXT("Property mismatch: ") + Name);
    Target->Modify();
    if (UStaticMeshComponent* Mesh = Cast<UStaticMeshComponent>(Target); Mesh && Name == TEXT("StaticMesh"))
    {
        auto* Object = CastFieldChecked<FObjectProperty>(Field);
        return Mesh->SetStaticMesh(Cast<UStaticMesh>(Object->GetObjectPropertyValue(Data))) ||
            PropertyError(Error, TEXT("Cannot change StaticMesh on this component"));
    }
    Field->SetValue_InContainer(Target, Expected.Data);
    return true;
}
}
