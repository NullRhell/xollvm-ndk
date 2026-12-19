# Documentação do xOLLVM

Índice em português para navegar pelo código, configurar o compilador, entender os passes e executar os testes.

## Comece aqui

- [README principal](../README.md) — visão geral, instalação no Android NDK r30, integração com Android Studio e opções mais comuns.
- [Guia do usuário](USER.md) — anotações `obf:`, parâmetros, flags do Clang/LLVM, perfis de uso, relatórios e solução de problemas.
- [Compilação](BUILD.md) — dependências, configuração CMake e geração do compilador/plugin.
- [Notas para desenvolvimento](DEV.md) — arquitetura interna, registro dos passes, pipeline, sementes, orçamento de IR e como adicionar um pass.
- [Suíte de testes](TESTS.md) — testes de regressão, execução local, alvos cruzados e relatórios.
- [Perfis de compilação e seleção inteligente](PERFIS.md) — perfis `fast`, `balanced`, `hardened`, `vm-diverse` e seleção determinística por métricas LLVM.

## Passes e mecanismos

- [Passes indiretos](INDIRECT.md) — `indbr`, `icall`, `indgv`, tabela criptografada, PIC e Android.
- [Máquina virtual](VM.md) — arquitetura, bytecode, conjunto de instruções, opções e limitações.
- [Mesclagem de funções](FMERGE.md) — grupos, critérios de elegibilidade e transformação.
- [Strings globais persistentes](global-strings.md) — strings cujo endereço precisa permanecer estável.
- [Strings em seções explícitas](string-sections.md) — casos preservados pelo `strenc`.
- [Metadados de assinaturas Embind](embind-signatures.md) — compatibilidade com Emscripten/Embind.
- [Ofuscação do programa inteiro](whole-program.md) — seleção global de passes por unidade de tradução.
- [Compatibilidade da API LLVM](llvm-compatibility.md) — diferenças de API entre versões e validação.

## Manutenção e auditorias

- [Auditoria da Fase 1](PHASE1_AUDIT.md) — achados, alterações realizadas e validações ainda pendentes.
- [Opção rdtscStretch](optional-rdtsc.md) — habilitação condicional do componente de temporização x86.
- [Cabeçalho de anotações](obf_annotations.h) — macros e exemplos de anotações.

## Organização do repositório

| Caminho | Responsabilidade |
|---|---|
| `include/llvm/Transforms/Obfuscator/` | Interfaces, configurações e cabeçalhos dos passes |
| Arquivos `*.cpp` na raiz | Implementações dos passes e do pipeline |
| `registration/` | Registro central dos passes e entrada do plugin |
| `utils/cases/` | Casos de teste declarativos |
| `utils/programs/` | Modelos C/C++ usados pelos testes |
| `utils/gates/` | Verificações estruturais do LLVM IR |
| `utils/runner/` | Execução, comparação e geração de relatórios |
| `.github/workflows/` | Compilação e validação automatizadas; `validate-harness.yml` verifica sintaxe Python, catálogo de testes e o novo modelo de regressão do `indgv` |
| `docs/` | Documentação técnica e guias |
| `profiles/` | Perfis versionados de compilação e critérios de seleção de funções |
| `utils/obf_profile.py` | Seletor determinístico baseado nas métricas JSONL do LLVM |

## Convenções

- Os identificadores dos passes, nomes de flags, opções de compilador, caminhos, símbolos e trechos de código permanecem em inglês para manter compatibilidade com LLVM e com os scripts.
- A documentação explicativa voltada ao usuário deve ser escrita em português brasileiro.
- Não mova arquivos de implementação ou testes sem atualizar todos os caminhos de CMake, includes, scripts e workflows.
- Registre no relatório quando uma validação foi apenas estática. Não descreva como testado aquilo que não foi compilado ou executado.
- Ofuscação aumenta o custo de análise, mas não substitui autenticação, controle de acesso, gestão de segredos ou validações no servidor.

## Estado da tradução

O README principal já está em português. O guia de passes indiretos também foi traduzido e atualizado. Os demais guias técnicos ainda precisam de tradução progressiva; exemplos de código e identificadores técnicos devem permanecer intactos.
