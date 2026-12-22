import * as path from "path";
import * as vscode from "vscode";
import {
  LanguageClient,
  LanguageClientOptions,
  ServerOptions,
} from "vscode-languageclient/node";

let client: LanguageClient | undefined;

export function activate(context: vscode.ExtensionContext): void {
  const cfg = vscode.workspace.getConfiguration("verysl");
  const serverPath = cfg.get<string>("serverPath", "vsl");
  const profiles = cfg.get<string[]>("profiles", []);
  const cacheDirCfg = cfg.get<string>("cacheDir", ".vsl-cache");
  const workspaceRoot = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath ?? "";

  const args: string[] = ["lsp"];
  for (const prof of profiles) {
    const resolved = path.isAbsolute(prof) ? prof : path.join(workspaceRoot, prof);
    args.push("--profile", resolved);
  }

  const cacheDir =
    cacheDirCfg && workspaceRoot && !path.isAbsolute(cacheDirCfg)
      ? path.join(workspaceRoot, cacheDirCfg)
      : cacheDirCfg;

  const serverOptions: ServerOptions = {
    command: serverPath,
    args,
  };

  const clientOptions: LanguageClientOptions = {
    documentSelector: [{ scheme: "file", language: "verysl" }],
    initializationOptions: {
      cacheDir,
      projectRoot: workspaceRoot,
    },
    synchronize: {
      fileEvents: vscode.workspace.createFileSystemWatcher("**/*.vsl"),
    },
  };

  client = new LanguageClient(
    "verysl-lsp",
    "verySL Language Server",
    serverOptions,
    clientOptions
  );

  context.subscriptions.push(client);
  void client.start();
}

export function deactivate(): Thenable<void> | undefined {
  return client?.stop();
}
