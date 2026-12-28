# Documentação do xOLLVM

Este índice organiza os guias por tarefa. Identificadores de passes, flags e APIs permanecem em inglês para corresponder ao código.

## Começar e usar

- [README principal](../README.md) — visão geral e exemplo inicial.
- [Guia do usuário](USER.md) — anotações, parâmetros e solução de problemas.
- [Compilação](BUILD.md) — Build 0.5: toolchains Windows x64, Linux x86_64/ARM64, macOS ARM64, NDK r30 completo para Windows e Termux.
- [Termux ARM64](TERMUX.md) — NDK r30 com host `linux-aarch64` para Android API 24+.
- [Perfis](PERFIS.md) — níveis de proteção e seleção inteligente.
- [Function Partitioning](FUNCTION_PARTITIONING.md) — extração individual de loops.
- [Function Outline](FUNCTION_OUTLINE.md) — extração conservadora de blocos básicos para helpers.
- [Guia do usuário — outline](USER.md#outline) — extração de blocos para helpers `.obf.out.<hex>` (`outline` / `func-outline`).
- [Guia do usuário — bogusfuncs](USER.md#bogusfuncs) — decoys `.obf.aux.<hex>` ancorados por ramo opaco.
- [Guia do usuário — stub](USER.md#stub) — trampolim de funções exportadas (`stub` / `exportstub`).
- [Guia do usuário — cmpobf](USER.md#cmpobf) — ofuscação de comparações inteiras.
- [Guia do usuário — rodatasplit](USER.md#rodatasplit) — fatiamento de tabelas `.rodata`.
- [Guia do usuário — varsplit](USER.md#varsplit) — split de allocas locais `i32`/`i64`.
- [Guia do usuário — stackobf](USER.md#stackobf) — arena de stack, SP dinâmico e locals espalhados.
- [Shuffle Operations](SHUFFLE_OPERATIONS.md) — reordenação local e segura de operações independentes.
- [Struct Access](STRUCT_ACCESS.md) — acesso a campos por offsets calculados via DataLayout.
- [Alias Access](ALIAS_ACCESS.md) — indireção por slots de ponteiro para variáveis locais elegíveis.
- [Basic Block Duplication](BASIC_BLOCK_DUPLICATION.md) — duplicação conservadora de blocos puros com atualização de PHIs.
- [Revisão de strings e chamadas](STRING_CALL_SECURITY_REVIEW.md) — comparação de cifras, indirect calls e ADec AArch64.
- [Binary Watermarking](BINARY_WATERMARKING.md) — inserir e verificar marca no binário final.

## Referência dos mecanismos

- [Passes indiretos e Call Hiding](INDIRECT.md) — ocultação de chamadas com `callhiding`/`icall` e virtualização com `vcall`.
- [Máquina virtual](VM.md)
- [Mesclagem de funções](FMERGE.md)
- [Ofuscação de programa inteiro](whole-program.md)
- [Strings globais persistentes](global-strings.md)
- [Strings em seções explícitas](string-sections.md)
- [Assinaturas Embind](embind-signatures.md)

## Desenvolvimento e qualidade

- [Notas de desenvolvimento](DEV.md)
- [Suíte de testes](TESTS.md)
- [Compatibilidade LLVM](llvm-compatibility.md)
- [Auditoria técnica](PHASE1_AUDIT.md)
- [Auditoria Hikari e branch de teste](HIKARI_AUDIT.md)
- [Auditoria de outros projetos OLLVM](OTHER_OLLVM_AUDIT.md)
- [rdtscStretch opcional](optional-rdtsc.md)

## Mapa do repositório

| Diretório | Conteúdo |
|---|---|
| `*.cpp` na raiz | Implementações dos passes e pipeline |
| `include/llvm/Transforms/Obfuscator/` | Interfaces e configurações |
| `registration/` | Registro do plugin |
| `profiles/` | Perfis versionados |
| `utils/cases/` | Casos declarativos de teste |
| `utils/programs/` | Fontes de teste |
| `utils/gates/` | Verificações de IR |
| `utils/runner/` | Execução, comparação e relatórios |
| `.github/workflows/` | CI e builds |
| `docs/` | Guias e auditorias |

## Convenções

- `split` divide blocos básicos na mesma função.
- `fpart` cria uma função auxiliar ao extrair um loop natural elegível.
- Binary Watermarking atua no arquivo linkado, não no LLVM IR.
- Build, verificação de IR, runtime e benchmark são níveis diferentes de validação.
