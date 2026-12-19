# Documentação do xOLLVM

Este índice organiza os guias por tarefa. Os exemplos estão em português brasileiro; identificadores de passes, flags, nomes de API e código permanecem como no projeto para preservar compatibilidade.

## 1. Começar e usar

- [README principal](../README.md) — visão geral, integração com Android Studio, passes e limitações.
- [Guia do usuário](USER.md) — sintaxe obf:, anotações, flags e solução de problemas.
- [Perfis de compilação](PERFIS.md) — fast, balanced, hardened, vm-diverse e seleção por métricas.
- [Function Partitioning](FUNCTION_PARTITIONING.md) — extração de loops para funções auxiliares e configuração individual.
- [Compilação](BUILD.md) — plugin LLVM 21.1.8, toolchain Windows/NDK e Termux.

## 2. Passes e mecanismos

- [Passes indiretos](INDIRECT.md) — indbr, icall, indgv, tabelas de ponteiros e PIC.
- [Máquina virtual](VM.md) — arquitetura, bytecode, opções, diversificação e limites.
- [Mesclagem de funções](FMERGE.md) — agrupamento e transformação por fmerge.
- [Ofuscação do programa inteiro](whole-program.md) — políticas globais e seleção por unidade de tradução.
- [Strings globais persistentes](global-strings.md) — strings cujo endereço precisa permanecer estável.
- [Strings em seções explícitas](string-sections.md) — casos preservados pelo strenc.
- [Assinaturas Embind](embind-signatures.md) — compatibilidade com Emscripten/Embind.

## 3. Desenvolvimento e validação

- [Notas de desenvolvimento](DEV.md) — arquitetura, registro de passes, pipeline, sementes e orçamento de IR.
- [Suíte de testes](TESTS.md) — testes de regressão, comparações, execução cross-target e relatórios.
- [Compatibilidade LLVM](llvm-compatibility.md) — diferenças entre versões e pontos de integração.
- [Auditoria técnica](PHASE1_AUDIT.md) — achados, correções realizadas e validações pendentes.
- [Opção rdtscStretch](optional-rdtsc.md) — habilitação condicional da técnica x86.

## 4. Mapa do repositório

| Caminho | Responsabilidade |
|---|---|
| *.cpp na raiz | Implementações dos passes e do pipeline |
| include/llvm/Transforms/Obfuscator/ | Interfaces, configurações e análises |
| registration/ | Registro central e entrada do plugin |
| profiles/ | Perfis versionados |
| utils/cases/ | Casos de teste declarativos |
| utils/programs/ | Modelos C/C++ dos casos |
| utils/gates/ | Verificações estruturais do LLVM IR |
| utils/runner/ | Execução, comparação e relatórios |
| .github/workflows/ | Compilação e validação automatizadas |
| docs/ | Guias, auditorias e documentação técnica |

## 5. Convenções

1. split significa divisão de blocos básicos dentro da mesma função.
2. fpart significa Function Partitioning: cria uma função auxiliar ao extrair um loop natural elegível.
3. Um pass documentado como disponível ainda precisa ser validado na versão do LLVM, no alvo e na ABI usados pela aplicação.
4. Validação estática, teste de IR, teste de runtime e benchmark são níveis diferentes de evidência.
5. Ofuscação não substitui autenticação, autorização, gestão de segredos ou validações no servidor.
