// ESLint flat config for GJS / GNOME Shell extensions, following the rules
// GNOME Shell itself uses (gjs globals, ES modules, 4-space indent).
import js from '@eslint/js';
import jsdoc from 'eslint-plugin-jsdoc';

const gjsGlobals = {
    ARGV: 'readonly',
    Debugger: 'readonly',
    GIRepositoryGType: 'readonly',
    globalThis: 'readonly',
    imports: 'readonly',
    Intl: 'readonly',
    log: 'readonly',
    logError: 'readonly',
    print: 'readonly',
    printerr: 'readonly',
    console: 'readonly',
    TextDecoder: 'readonly',
    TextEncoder: 'readonly',
    // GNOME Shell
    global: 'readonly',
    _: 'readonly',
    C_: 'readonly',
    N_: 'readonly',
    ngettext: 'readonly',
};

export default [
    js.configs.recommended,
    {
        files: ['extension/**/*.js', 'tools/**/*.js'],
        plugins: {jsdoc},
        languageOptions: {
            ecmaVersion: 2022,
            sourceType: 'module',
            globals: gjsGlobals,
        },
        rules: {
            'indent': ['error', 4, {SwitchCase: 0, ignoredNodes: [
                'ConditionalExpression',
                // GNOME style: GObject.registerClass(class Foo {...}) body is not indented
                'CallExpression[callee.object.name=GObject][callee.property.name=registerClass] > ClassExpression:first-child',
            ]}],
            'quotes': ['error', 'single', {avoidEscape: true}],
            'semi': ['error', 'always'],
            'comma-dangle': ['error', 'always-multiline'],
            'eqeqeq': ['error', 'smart'],
            'no-unused-vars': ['error', {argsIgnorePattern: '^_', varsIgnorePattern: '^_'}],
            'prefer-const': 'error',
            'no-var': 'error',
            'object-curly-spacing': ['error', 'never'],
            'arrow-parens': ['error', 'as-needed'],
            'no-shadow': 'error',
            'jsdoc/check-param-names': 'error',
            'jsdoc/check-tag-names': 'error',
            'jsdoc/require-param-type': 'error',
        },
    },
];
