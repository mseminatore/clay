"use strict";
Object.defineProperty(exports, "__esModule", { value: true });
exports.activate = activate;
exports.deactivate = deactivate;
const vscode = require("vscode");
const path = require("path");
class ClayDebugAdapterFactory {
    createDebugAdapterDescriptor(session, _executable) {
        const config = session.configuration;
        const clayPath = config.clayPath || 'clay';
        const program = config.program;
        // the folder the session belongs to (the first one if it has none)
        const folder = (session.workspaceFolder ?? vscode.workspace.workspaceFolders?.[0])?.uri.fsPath;
        let resolvedProgram = program;
        if (program && !path.isAbsolute(program) && folder) {
            resolvedProgram = path.join(folder, program);
        }
        const normalizedClayPath = path.normalize(clayPath);
        const normalizedProgram = path.normalize(resolvedProgram);
        // The program's working directory: launch.json's "cwd" (relative to
        // the workspace folder), else the workspace folder, else, with no
        // folder open, the program's own directory
        let cwd = config.cwd;
        if (cwd && !path.isAbsolute(cwd) && folder) {
            cwd = path.join(folder, cwd);
        }
        if (!cwd) {
            cwd = folder ?? (program ? path.dirname(normalizedProgram) : undefined);
        }
        console.log(`Clay DAP: launching "${normalizedClayPath}" --dap "${normalizedProgram}" in ${cwd}`);
        return new vscode.DebugAdapterExecutable(normalizedClayPath, ['--dap', normalizedProgram], {
            cwd: cwd ? path.normalize(cwd) : undefined
        });
    }
}
class ClayDebugConfigProvider {
    resolveDebugConfiguration(folder, config, _token) {
        if (!config.program) {
            const editor = vscode.window.activeTextEditor;
            if (editor && editor.document.languageId === 'clay') {
                config.program = editor.document.uri.fsPath;
            }
        }
        if (!config.clayPath) {
            config.clayPath = 'clay';
        }
        if (!config.type) {
            config.type = 'clay';
        }
        if (!config.request) {
            config.request = 'launch';
        }
        if (!config.name) {
            config.name = 'Debug Clay Program';
        }
        console.log('Clay DAP config:', JSON.stringify(config));
        return config;
    }
    resolveDebugConfigurationWithSubstitutedVariables(folder, config, _token) {
        console.log('Clay DAP resolved config:', JSON.stringify(config));
        return config;
    }
}
function activate(context) {
    console.log('Clay Language extension activating...');
    const factory = new ClayDebugAdapterFactory();
    const configProvider = new ClayDebugConfigProvider();
    context.subscriptions.push(vscode.debug.registerDebugConfigurationProvider('clay', configProvider), vscode.debug.registerDebugAdapterDescriptorFactory('clay', factory));
    console.log('Clay debug adapter registered for type "clay"');
}
function deactivate() { }
//# sourceMappingURL=extension.js.map