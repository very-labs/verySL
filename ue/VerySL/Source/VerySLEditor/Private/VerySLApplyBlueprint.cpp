#include "VerySLApply.h"

#include "Blueprint/WidgetTree.h"
#include "Components/PanelSlot.h"
#include "Components/PanelWidget.h"
#include "Components/SceneComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CustomEvent.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Misc/DefaultValueHelper.h"
#include "UObject/UnrealType.h"
#include "WidgetBlueprint.h"

#include <cerrno>
#include <cstdlib>

namespace VerySLApply
{
namespace Blueprint
{
using K2 = UEdGraphSchema_K2;

bool Fail(FString& Error, const TCHAR* Reason)
{
    Error = Reason;
    return false;
}

bool ValidName(const FString& Name)
{
    return Name.Len() < NAME_SIZE && !FName(*Name).IsNone() && FName::IsValidXName(Name, INVALID_OBJECTNAME_CHARACTERS);
}

bool Available(UBlueprint* BP, const FString& Name)
{
    if (FKismetNameValidator(BP).IsValid(Name) != EValidatorResult::Ok) return false;
    const FName Member(*Name);
    if (const UWidgetBlueprint* WidgetBP = Cast<UWidgetBlueprint>(BP))
    {
        if (WidgetBP->WidgetVariableNameToGuidMap.Contains(Member)) return false;
    }
    for (const UEdGraph* Graph : BP->UbergraphPages)
    {
        if (!Graph) continue;
        for (const UEdGraphNode* Node : Graph->Nodes)
        {
            const UK2Node_CustomEvent* Event = Cast<UK2Node_CustomEvent>(Node);
            if (Event && Event->CustomFunctionName == Member) return false;
        }
    }
    return true;
}

UClass* ScriptClass(const FString& Path, UClass* Base)
{
    if (!Path.StartsWith(TEXT("/Script/")) || Path.Len() >= NAME_SIZE) return nullptr;
    UClass* Class = FindObject<UClass>(nullptr, *Path);
    return Class && Class->IsChildOf(Base) && Class->GetPathName() == Path ? Class : nullptr;
}

bool Creatable(UClass* Class)
{
    return !Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists);
}

bool Integer(const FString& Value, int64& Result)
{
    return FDefaultValueHelper::ParseInt64(Value, Result) && LexToString(Result) == Value;
}

bool Int32(const FString& Value, int32& Result)
{
    int64 Number;
    if (!Integer(Value, Number) || Number < MIN_int32 || Number > MAX_int32) return false;
    Result = static_cast<int32>(Number);
    return true;
}

template<class PropertyType, class ValueType>
bool DefaultMatches(const UObject* CDO, FName Name, const ValueType& Value)
{
    if (!CDO) return true;
    const PropertyType* Property = FindFProperty<PropertyType>(CDO->GetClass(), Name);
    return Property && Property->GetPropertyValue_InContainer(CDO) == Value;
}

bool CheckDefault(const UObject* CDO, FName Name, const FEdGraphPinType& Type, const FString& Value)
{
    if (Type.PinCategory == K2::PC_String) return DefaultMatches<FStrProperty>(CDO, Name, Value);
    if (Type.PinCategory == K2::PC_Name) return Value.Len() < NAME_SIZE && DefaultMatches<FNameProperty>(CDO, Name, FName(*Value));
    if (Type.PinCategory == K2::PC_Boolean)
    {
        return (Value == TEXT("true") || Value == TEXT("false") || Value == TEXT("0") || Value == TEXT("1")) &&
            DefaultMatches<FBoolProperty>(CDO, Name, Value.ToBool());
    }
    if (Type.PinCategory == K2::PC_Int)
    {
        int32 Number;
        return Int32(Value, Number) && DefaultMatches<FIntProperty>(CDO, Name, Number);
    }
    if (Type.PinCategory == K2::PC_Int64)
    {
        int64 Number;
        return Integer(Value, Number) && DefaultMatches<FInt64Property>(CDO, Name, Number);
    }
    const auto Text = StringCast<ANSICHAR>(*Value);
    char* End = nullptr;
    errno = 0;
    if (Type.PinSubCategory == K2::PC_Float)
    {
        const float Number = std::strtof(Text.Get(), &End);
        return errno != ERANGE && End != Text.Get() && End == Text.Get() + Text.Length() && FMath::IsFinite(Number) &&
            DefaultMatches<FFloatProperty>(CDO, Name, Number);
    }
    const double Number = std::strtod(Text.Get(), &End);
    return errno != ERANGE && End != Text.Get() && End == Text.Get() + Text.Length() && FMath::IsFinite(Number) &&
        DefaultMatches<FDoubleProperty>(CDO, Name, Number);
}

bool Variable(UBlueprint* BP, bool Verify, const FStep& Step, FString& Error)
{
    const FString& Type = Step.Get(TEXT("Type"));
    FEdGraphPinType Pin;
    if (Type == TEXT("Bool")) Pin.PinCategory = K2::PC_Boolean;
    else if (Type == TEXT("Int") || Type == TEXT("Int32")) Pin.PinCategory = K2::PC_Int;
    else if (Type == TEXT("Int64")) Pin.PinCategory = K2::PC_Int64;
    else if (Type == TEXT("String")) Pin.PinCategory = K2::PC_String;
    else if (Type == TEXT("Name")) Pin.PinCategory = K2::PC_Name;
    else if (Type == TEXT("Float") || Type == TEXT("Double"))
    {
        Pin.PinCategory = K2::PC_Real;
        Pin.PinSubCategory = Type == TEXT("Float") ? K2::PC_Float : K2::PC_Double;
    }
    else return Fail(Error, TEXT("Unsupported Variable Type"));

    const FString& Label = Step.Get(TEXT("Name"));
    const FName Name(*Label);
    const FString& Value = Step.Get(TEXT("Default"));
    const bool HasValue = Step.Fields.Contains(TEXT("Default"));
    if (HasValue && !CheckDefault(nullptr, Name, Pin, Value)) return Fail(Error, TEXT("Invalid Variable Default"));
    const int32 Index = FBlueprintEditorUtils::FindNewVariableIndex(BP, Name);
    if (Index != INDEX_NONE)
    {
        const FBPVariableDescription& Existing = BP->NewVariables[Index];
        if (Existing.VarType != Pin) return Fail(Error, TEXT("Variable type mismatch"));
        if (!HasValue || !Verify) return true;
        const UObject* CDO = BP->GeneratedClass ? BP->GeneratedClass->GetDefaultObject(false) : nullptr;
        return (CDO && CheckDefault(CDO, Name, Pin, Value)) || Fail(Error, TEXT("Variable default mismatch"));
    }
    if (Verify) return Fail(Error, TEXT("Variable not found"));
    return (Available(BP, Label) && FBlueprintEditorUtils::AddMemberVariable(BP, Name, Pin, Value)) || Fail(Error, TEXT("Cannot add variable"));
}

bool Component(UBlueprint* BP, FContext& Context, const FStep& Step, FString& Error)
{
    USimpleConstructionScript* SCS = BP->SimpleConstructionScript;
    UClass* Class = ScriptClass(Step.Get(TEXT("Class")), USceneComponent::StaticClass());
    if (!Class || !SCS || !Cast<UBlueprintGeneratedClass>(BP->GeneratedClass)) return Fail(Error, TEXT("Expected SceneComponent and actor Blueprint"));
    const FString& Label = Step.Get(TEXT("Name"));
    const FName Name(*Label);
    const FString& ParentId = Step.Get(TEXT("Parent"));
    USCS_Node* Parent = nullptr;
    if (!ParentId.IsEmpty())
    {
        USceneComponent* Template = Cast<USceneComponent>(Context.Find(ParentId));
        if (!Template) return Fail(Error, TEXT("Expected a bound component Parent"));
        for (USCS_Node* Candidate : SCS->GetAllNodes())
        {
            if (Candidate && Candidate->ComponentTemplate == Template) Parent = Candidate;
        }
    }
    else if (SCS->GetRootNodes().Contains(SCS->GetDefaultSceneRootNode())) Parent = SCS->GetDefaultSceneRootNode();
    else SCS->GetSceneRootComponentTemplate(true, &Parent);

    USCS_Node* Node = SCS->FindSCSNode(Name);
    if (Node)
    {
        if (Node->GetVariableName() != Name || !Node->ComponentTemplate || Node->ComponentTemplate->GetClass() != Class ||
            (!Parent || (Node != Parent && !Parent->GetChildNodes().Contains(Node)) || (Node == Parent && !ParentId.IsEmpty())))
            return Fail(Error, TEXT("Component name, class or attachment mismatch"));
    }
    else
    {
        if (Context.bVerify) return Fail(Error, TEXT("Component not found"));
        if (!Parent || !SCS->GetAllNodes().Contains(Parent)) return Fail(Error, TEXT("Expected a local scene root or Component Parent"));
        const FString TemplateName = Label + USimpleConstructionScript::ComponentTemplateNameSuffix;
        if (!Creatable(Class) || !Available(BP, Label) || TemplateName.Len() >= NAME_SIZE ||
            SCS->GenerateNewComponentName(Class, Name) != Name || FindObject<UObject>(BP->GeneratedClass, *TemplateName))
            return Fail(Error, TEXT("Invalid component class or name collision"));
        BP->Modify();
        SCS->Modify();
        Parent->Modify();
        Node = SCS->CreateNode(Class, Name);
        if (!Node || Node->GetVariableName() != Name || !Node->ComponentTemplate) return Fail(Error, TEXT("Cannot create component template"));
        Parent->AddChildNode(Node);
    }
    return Context.Bind(Step.Id, Node->ComponentTemplate, Error);
}

bool Widget(UWidgetBlueprint* BP, FContext& Context, const FStep& Step, FString& Error)
{
    UWidgetTree* Tree = BP ? BP->WidgetTree.Get() : nullptr;
    if (!Tree) return Fail(Error, TEXT("Expected a Widget Blueprint with a widget tree"));
    if (Step.Kind == TEXT("Slot"))
    {
        UWidget* Child = Cast<UWidget>(Context.Find(Step.Get(TEXT("Widget"))));
        if (!Child || Child->GetOuter() != Tree || !Child->Slot || !Child->GetParent()) return Fail(Error, TEXT("Widget has no panel slot"));
        return Context.Bind(Step.Id, Child->Slot, Error);
    }
    UClass* Class = ScriptClass(Step.Get(TEXT("Class")), UWidget::StaticClass());
    if (!Class) return Fail(Error, TEXT("Invalid Widget Class"));
    const FString& Label = Step.Get(TEXT("Name"));
    const FName Name(*Label);
    const FString& ParentId = Step.Get(TEXT("Parent"));
    UPanelWidget* Parent = ParentId.IsEmpty() ? nullptr : Cast<UPanelWidget>(Context.Find(ParentId));
    if (!ParentId.IsEmpty() && (!Parent || Parent->GetOuter() != Tree)) return Fail(Error, TEXT("Invalid panel Parent"));
    UWidget* Child = Tree->FindWidget(Name);
    if (Child)
    {
        if (!Child->IsA(Class) || Child->GetOuter() != Tree || (Parent ? Child->GetParent() != Parent : Tree->RootWidget != Child))
            return Fail(Error, TEXT("Widget class or parent mismatch"));
    }
    else
    {
        if (Context.bVerify) return Fail(Error, TEXT("Widget not found"));
        if (Parent ? !Parent->CanAddMoreChildren() : Tree->RootWidget != nullptr) return Fail(Error, TEXT("Widget would replace existing content"));
        if (!Creatable(Class) || !Available(BP, Label) || FindObject<UObject>(Tree, *Label))
            return Fail(Error, TEXT("Invalid widget class or name collision"));
        BP->Modify();
        Tree->Modify();
        Child = Tree->ConstructWidget<UWidget>(Class, Name);
        if (!Child) return Fail(Error, TEXT("Cannot construct widget"));
        if (Parent)
        {
            Parent->Modify();
            if (!Parent->AddChild(Child)) return Fail(Error, TEXT("Cannot add widget to panel"));
        }
        else Tree->RootWidget = Child;
        BP->OnVariableAdded(Name);
    }
    return Context.Bind(Step.Id, Child, Error);
}

bool Link(UBlueprint* BP, FContext& Context, const FStep& Step, FString& Error)
{
    UEdGraphNode* From = Cast<UEdGraphNode>(Context.Find(Step.Get(TEXT("From"))));
    UEdGraphNode* To = Cast<UEdGraphNode>(Context.Find(Step.Get(TEXT("To"))));
    UEdGraph* Graph = IsValid(From) ? From->GetGraph() : nullptr;
    if (!Graph || !IsValid(To) || Graph != To->GetGraph() || !BP->UbergraphPages.Contains(Graph) ||
        !Graph->Nodes.Contains(From) || !Graph->Nodes.Contains(To) || From == To || FBlueprintEditorUtils::IsGraphReadOnly(Graph))
        return Fail(Error, TEXT("Expected two bound nodes in the same event graph"));
    const FString& Output = Step.Get(TEXT("Output"));
    const FString& Input = Step.Get(TEXT("Input"));
    UEdGraphPin* Out = Output.Len() < NAME_SIZE ? From->FindPin(Output, EGPD_Output) : nullptr;
    UEdGraphPin* In = Input.Len() < NAME_SIZE ? To->FindPin(Input, EGPD_Input) : nullptr;
    if (!Out || !In || Out->bOrphanedPin || In->bOrphanedPin || Out->bNotConnectable || In->bNotConnectable)
        return Fail(Error, TEXT("Missing or non-connectable output/input pin"));
    const K2* Schema = Cast<K2>(Graph->GetSchema());
    const bool Linked = Out->LinkedTo.Contains(In);
    if (!Schema || Linked != In->LinkedTo.Contains(Out)) return Fail(Error, TEXT("Invalid graph or asymmetric link"));
    if (Step.Kind.Equals(TEXT("Disconnect")))
    {
        if (Context.bVerify) return !Linked || Fail(Error, TEXT("Pins are still linked"));
        if (!Linked) return Fail(Error, TEXT("Missing link to disconnect"));
        Graph->Modify();
        From->Modify();
        To->Modify();
        Schema->BreakSinglePinLink(Out, In);
        return !Out->LinkedTo.Contains(In) && !In->LinkedTo.Contains(Out);
    }
    if (Linked) return true;
    if (Context.bVerify) return Fail(Error, TEXT("Link not found"));
    if (Schema->CanCreateConnection(Out, In).Response != CONNECT_RESPONSE_MAKE)
        return Fail(Error, TEXT("Link requires disconnection, conversion or incompatible pins"));
    Graph->Modify();
    From->Modify();
    To->Modify();
    return Schema->TryCreateConnection(Out, In) || Fail(Error, TEXT("Cannot connect pins"));
}

UFunction* FunctionFor(UBlueprint* BP, UEdGraph* Graph, const FString& Path)
{
    FString Owner, Name;
    if (!Path.Split(TEXT(":"), &Owner, &Name) || !ValidName(Name)) return nullptr;
    UClass* Class = ScriptClass(Owner, UObject::StaticClass());
    UFunction* Function = Class ? Class->FindFunctionByName(FName(*Name), EIncludeSuperFlag::ExcludeSuper) : nullptr;
    if (!Function || !Function->HasAllFunctionFlags(FUNC_Static | FUNC_BlueprintCallable)) return nullptr;
    const uint32 Types = K2::FT_Imperative | K2::FT_Pure | K2::FT_Const;
    return GetDefault<K2>()->CanFunctionBeUsedInGraph(BP->GeneratedClass, Function, Graph, Types, false) ? Function : nullptr;
}

bool GraphStep(UBlueprint* BP, FContext& Context, const FStep& Step, FString& Error)
{
    const FString& GuidText = Step.Get(TEXT("Guid"));
    FGuid Guid;
    if (!FGuid::ParseExact(GuidText, GuidText.Len() == 32 ? EGuidFormats::Digits : EGuidFormats::DigitsWithHyphens, Guid) || !Guid.IsValid())
        return Fail(Error, TEXT("Invalid node Guid"));
    const FString& GraphName = Step.Get(TEXT("Graph"));
    UEdGraph* Graph = nullptr;
    UEdGraphNode* Node = nullptr;
    for (UEdGraph* Page : BP->UbergraphPages)
    {
        if (!Page) continue;
        if (GraphName.IsEmpty() ? Page->GetFName() == K2::GN_EventGraph : Page->GetName() == GraphName) Graph = Page;
        for (UEdGraphNode* Candidate : Page->Nodes)
        {
            if (Candidate && Candidate->NodeGuid == Guid)
            {
                if (Node) return Fail(Error, TEXT("Ambiguous node Guid"));
                Node = Candidate;
            }
        }
    }
    if (!Graph || Graph->GetOuter() != BP || Graph->GetSchema() != GetDefault<K2>() || Graph->GetSchema()->GetGraphType(Graph) != GT_Ubergraph ||
        FBlueprintEditorUtils::IsGraphReadOnly(Graph) || (Node && Node->GetGraph() != Graph))
        return Fail(Error, TEXT("Missing, protected or mismatched event graph"));
    if (Step.Kind == TEXT("RemoveNode"))
    {
        if (Context.bVerify) return !Node || Fail(Error, TEXT("Node still exists"));
        if (!Node || (Node->GetClass() != UK2Node_CustomEvent::StaticClass() && Node->GetClass() != UK2Node_CallFunction::StaticClass()) ||
            !Node->CanUserDeleteNode() || Context.Objects.FindKey(Node)) return Fail(Error, TEXT("Missing, protected or already bound node"));
        Graph->Modify();
        FBlueprintEditorUtils::RemoveNode(BP, Node, true);
        return !Graph->Nodes.Contains(Node) || Fail(Error, TEXT("Node removal failed"));
    }
    int32 X = Node ? Node->NodePosX : 0;
    int32 Y = Node ? Node->NodePosY : 0;
    if ((Step.Fields.Contains(TEXT("X")) && !Int32(Step.Get(TEXT("X")), X)) ||
        (Step.Fields.Contains(TEXT("Y")) && !Int32(Step.Get(TEXT("Y")), Y))) return Fail(Error, TEXT("Invalid node coordinates"));
    const bool Event = Step.Kind == TEXT("Event");
    const FString& Label = Step.Get(TEXT("Name"));
    UFunction* Function = Event ? nullptr : FunctionFor(BP, Graph, Step.Get(TEXT("Function")));
    if (!Event && !Function) return Fail(Error, TEXT("Expected a callable static Function"));
    if (Node)
    {
        const bool Match = Event ? Node->GetClass() == UK2Node_CustomEvent::StaticClass() && CastChecked<UK2Node_CustomEvent>(Node)->CustomFunctionName == FName(*Label)
            : Node->GetClass() == UK2Node_CallFunction::StaticClass() && CastChecked<UK2Node_CallFunction>(Node)->GetTargetFunction() == Function;
        if (!Match || Node->NodePosX != X || Node->NodePosY != Y) return Fail(Error, TEXT("Node type, target or position mismatch"));
    }
    else
    {
        if (Context.bVerify) return Fail(Error, TEXT("Node not found"));
        if (Event && !Available(BP, Label)) return Fail(Error, TEXT("Event name unavailable"));
        Graph->Modify();
        if (Event)
        {
            UK2Node_CustomEvent* NewEvent = NewObject<UK2Node_CustomEvent>(Graph, NAME_None, RF_Transactional);
            NewEvent->CustomFunctionName = FName(*Label);
            Node = NewEvent;
        }
        else
        {
            UK2Node_CallFunction* Call = NewObject<UK2Node_CallFunction>(Graph, NAME_None, RF_Transactional);
            Call->SetFromFunction(Function);
            Node = Call;
        }
        Node->NodeGuid = Guid;
        Node->NodePosX = X;
        Node->NodePosY = Y;
        Graph->AddNode(Node, false, false);
        Node->PostPlacedNewNode();
        Node->AllocateDefaultPins();
    }
    return Context.Bind(Step.Id, Node, Error);
}
}

bool BlueprintStep(FContext& Context, const FStep& Step, FString& Error)
{
    UBlueprint* BP = Cast<UBlueprint>(Context.Asset);
    if (!BP || BP->BlueprintType != BPTYPE_Normal) return Blueprint::Fail(Error, TEXT("Expected a normal Blueprint"));
    const FString& Kind = Step.Kind;
    const auto Is = [&Kind](const TCHAR* Value) { return Kind.Equals(Value, ESearchCase::CaseSensitive); };
    if ((Is(TEXT("Variable")) || Is(TEXT("Component")) || Is(TEXT("Widget")) || Is(TEXT("Event"))) &&
        !Blueprint::ValidName(Step.Get(TEXT("Name")))) return Blueprint::Fail(Error, TEXT("Invalid Name"));
    if (Is(TEXT("Variable"))) return Blueprint::Variable(BP, Context.bVerify, Step, Error);
    if (Is(TEXT("Component"))) return Blueprint::Component(BP, Context, Step, Error);
    if (Is(TEXT("Widget")) || Is(TEXT("Slot"))) return Blueprint::Widget(Cast<UWidgetBlueprint>(BP), Context, Step, Error);
    if (Is(TEXT("Link")) || Is(TEXT("Disconnect"))) return Blueprint::Link(BP, Context, Step, Error);
    if (Is(TEXT("Event")) || Is(TEXT("Call")) || Is(TEXT("RemoveNode"))) return Blueprint::GraphStep(BP, Context, Step, Error);
    return Blueprint::Fail(Error, TEXT("Unknown Blueprint step"));
}
}
