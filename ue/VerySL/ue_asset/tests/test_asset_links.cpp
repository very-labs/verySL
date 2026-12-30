#include "../src/package/asset_links.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using ext::ue_asset::detail::asset::resolve_links;

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

std::string change(std::string body, std::string_view from, std::string_view to) {
    body.replace(body.find(from), from.size(), to);
    return body;
}

void verify(const std::string& body, std::string_view diagnostic = {}, std::string_view source = {}) {
    auto input = text::parse_text("package /Game/Example\n" + body);
    check(!input.diags.has_errors(), "invalid fixture: " + body);
    auto& m = input.model;
    auto expected = text::print_model(m);
    if (!source.empty()) expected.insert(expected.rfind('}'), "    Source = " + std::string(source) + "\n");
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<std::string> diagnostics;
        resolve_links(m, diagnostics);
        std::string error;
        check(validate(m, &error), error);
        std::string messages;
        for (const auto& issue : diagnostics) messages += issue + '\n';
        check(diagnostic.empty() ? messages.empty() : messages.find(diagnostic) != std::string::npos,
              "expected '" + std::string(diagnostic) + "', got: " + messages);
        check(text::print_model(m) == expected, "unexpected changes: " + text::print_model(m));
    }
}

void components() {
    std::string body = R"(Actor : /Script/Engine.Actor {
        Left : /Script/Engine.SceneComponent { Size = 1 }
        Right : /Script/Engine.SceneComponent { Size = 2 }
        Script : /Script/Engine.SimpleConstructionScript {
            RootNodes = [Actor.Script.A, Actor.Script.B]
            A : /Script/Engine.SCS_Node { ChildNodes = [Actor.Script.C] }
            B : /Script/Engine.SCS_Node { ChildNodes = [Actor.Script.D] }
            C : /Script/Engine.SCS_Node { ComponentTemplate = Actor.Right }
            D : /Script/Engine.SCS_Node { ComponentTemplate = Actor.Left }
        }
    })";
    verify(body);
    verify(change(body, "Script.C", "Script.D"), "conflicting SCS attachment");
    std::swap(body.at(body.find("C]")), body.at(body.find("D]")));
    verify(body);
    verify(change(body, "Actor.Right", "Actor.Other"), "ComponentTemplate");
    verify(change(body, "Actor.Right", "Actor.Left"), "duplicate ComponentTemplate");
    verify(change(body, "Actor.Right", "Other.Mesh") + "\nOther { Mesh : /Script/Engine.SceneComponent {} }",
           "ComponentTemplate outside owner");
    verify(change(change(body, "Actor.Right", "Asset.Mesh"), "Actor {", "Actor { ClassGeneratedBy = Asset,") +
           "\nAsset : /Script/Engine.Blueprint { GeneratedClass = Actor, SimpleConstructionScript = Actor.Script, "
           "Mesh : /Script/Engine.SceneComponent {} }");
    verify(R"(Script : /Script/Engine.SimpleConstructionScript {
        A : /Script/Engine.SCS_Node { ChildNodes = [Script.B] }
        B : /Script/Engine.SCS_Node { ChildNodes = [Script.A] }
    })", "cyclic SCS attachment");
}

void widgets() {
    std::string body = R"(Ordinary : /Script/Example.Data { Parent = true }
    Design : /Script/UMG.WidgetTree {
        Panel : /Script/UMG.CanvasPanel {
            Slots = [Design.Panel.Box]
            Box : /Script/UMG.CanvasPanelSlot { Parent = Design.Panel, Content = Design.Title }
        }
        Title : /Script/UMG.TextBlock { Slot = Design.Panel.Box, Text = "one" }
    }
    Generated : /Script/UMG.WidgetTree {
        Panel : /Script/UMG.CanvasPanel {
            Slots = [Generated.Panel.Box]
            Box : /Script/UMG.CanvasPanelSlot { Parent = Generated.Panel, Content = Generated.Title }
        }
        Title : /Script/UMG.TextBlock { Slot = Generated.Panel.Box, Text = "two" }
    })";
    verify(body);
    verify(change(body, "Design.Title", "Generated.Title"), "invalid Content");
    verify(change(body, "Content = Design.Title", "Content = null"));
    verify(change(body, "Parent = Design", "Parent = Generated"), "Parent does not match");
    verify(change(body, "Slot = Design", "Slot = Generated"), "Content.Slot");
    verify(R"(Tree : /Script/UMG.WidgetTree {
        A : /Script/UMG.CanvasPanel { Slots = [Tree.A.S], S : /Script/UMG.CanvasPanelSlot { Parent = Tree.A, Content = Tree.B } }
        B : /Script/UMG.CanvasPanel { Slots = [Tree.B.S], S : /Script/UMG.CanvasPanelSlot { Parent = Tree.B, Content = Tree.A } }
    })", "cyclic WidgetTree");
}

void behavior() {
    std::string body = R"(Tree : /Script/AIModule.BehaviorTree {
        RootNode = Tree.Root
        BlackboardAsset = /Game/Data.Board
        Root : /Script/AIModule.BTComposite_Sequence {
            Children = [{ ChildTask = Tree.B, Decorators = [Tree.Guard] }, { ChildTask = Tree.A }]
        }
        A : /Script/AIModule.BTTask_MoveTo { Services = [Tree.Service] }
        B : /Script/AIModule.BTTask_Wait {}
        Guard : /Script/AIModule.BTDecorator_Blackboard {}
        Service : /Script/AIModule.BTService_DefaultFocus {}
    })";
    verify(body);
    verify(change(body, "Tree.Service", "Tree.Missing"), "Services");
    verify(change(body, "Tree.Guard", "Tree.Missing"), "Decorators");
    verify(change(body, "ChildTask = Tree.B", "ChildComposite = Tree.Root"), "cyclic BehaviorTree");
}

void niagara() {
    const std::string start = "Script : /Script/Niagara.NiagaraScript {\n";
    std::string rest = R"(
        VersionData = [
            { Version = { MajorVersion = 1, MinorVersion = 2, VersionGuid = "first" }, Source = Script.New }
            { Version = { MajorVersion = 1, MinorVersion = 1, VersionGuid = "second" }, Source = Script.Old }
        ]
        Old : /Script/NiagaraEditor.NiagaraScriptSource {
            NodeGraph = Script.Old.Graph
            Graph : /Script/NiagaraEditor.NiagaraGraph { Label = "old" }
        }
        New : /Script/NiagaraEditor.NiagaraScriptSource {
            NodeGraph = Script.New.Graph
            Graph : /Script/NiagaraEditor.NiagaraGraph { Label = "new" }
        }
    })";
    verify(start + "ExposedVersion = \"second\"" + rest, {}, "Script.Old");
    verify(start + "Version = { MajorVersion = 1, MinorVersion = 2 }" + rest, {}, "Script.New");
    verify(start + "Version = { MajorVersion = 1 }" + rest, "unresolved Niagara version");
    verify(start + rest, "ambiguous Niagara version");
    verify(start + "ExposedVersion = \"unknown\"" + rest, "unresolved Niagara version");
    verify(start + "ExposedVersion = \"0000\"" + change(rest, "first", "0000"), "unresolved Niagara version");
    verify(start + "ExposedVersion = \"first\"\nSource = Script.Old" + rest, "conflicting Niagara source");
    const auto first = start + "ExposedVersion = \"first\"";
    verify(first + change(rest, "second", "first"), "ambiguous Niagara version");
    verify(first + change(rest, "New.Graph", "New.Missing"), "NodeGraph");
    verify(first + change(rest, "NodeGraph = Script.New.Graph", "NodeGraph = Script.New"), "unresolved NodeGraph");
    verify(R"(Emitter : /Script/Niagara.NiagaraEmitter {
        Parent = /Game/Effects.Base
        ParentAtLastMerge = Emitter.Snapshot
        Snapshot : /Script/Niagara.NiagaraEmitter {}
    })");
}
}

int main() try {
    components();
    widgets();
    behavior();
    niagara();
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
