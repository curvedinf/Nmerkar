'use strict';

const vscode = require('vscode');
const { collectLabelTokens } = require('./label-tokens.js');
const data = require('./nmerkar-data.json');

const TOKEN_TYPES = ['function', 'parameter'];
const TOKEN_MODIFIERS = [];
const LEGEND = new vscode.SemanticTokensLegend(TOKEN_TYPES, TOKEN_MODIFIERS);

class NmerkarSemanticTokensProvider {
  provideDocumentSemanticTokens(document) {
    const tokens = collectLabelTokens(document.getText(), data);
    const builder = new vscode.SemanticTokensBuilder(LEGEND);
    for (const t of tokens) {
      const typeIndex = t.kind === 'parameter' ? 1 : 0;
      builder.push(t.line, t.character, t.length, typeIndex, 0);
    }
    return builder.build();
  }
}

function activate(context) {
  context.subscriptions.push(
    vscode.languages.registerDocumentSemanticTokensProvider(
      { language: 'nmerkar' },
      new NmerkarSemanticTokensProvider(),
      LEGEND
    )
  );
}

function deactivate() {}

module.exports = { activate, deactivate };
