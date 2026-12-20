# xOLLVM — LLVM 21.1.8 / Android NDK r30

O **xOLLVM** estende LLVM/Clang com passes de obfuscação para C/C++. A linha de desenvolvimento está na branch [Archaic](https://github.com/YanRhell/xollvm-ndk/tree/Archaic).

> **Referência:** LLVM 21.1.8. Consulte as execuções do CI para identificar exatamente quais plataformas e formatos foram compilados. Um build host não comprova compatibilidade de todas as ABIs Android.

Consulte [`docs/CALLS.md`](docs/CALLS.md) para a arquitetura dos passes de chamadas.

## Comece por aqui

| Objetivo | Guia |
|---|---|
| Instalar e integrar ao Android Studio | [Compilação](docs/BUILD.md) |
| Usar anotações e parâmetros | [Guia do usuário](docs/USER.md) |
| Escolher perfis e selecionar funções | [Perfis](docs/PERFIS.md) |
| Particionar loops individualmente | [Function Partitioning](docs/FUNCTION_PARTITIONING.md) |
| Extrair blocos básicos para helpers | [Function Outline](docs/FUNCTION_OUTLINE.md) |
| Embaralhar operações independentes | [Shuffle Operations](docs/SHUFFLE_OPERATIONS.md) |
| Ofuscar acessos a campos de structs | [Struct Access](docs/STRUCT_ACCESS.md) |
| Alias Access em variáveis locais | [Alias Access](docs/ALIAS_ACCESS.md) |
| Duplicar blocos básicos elegíveis | [Basic Block Duplication](docs/BASIC_BLOCK_DUPLICATION.md) |
| Revisão de strings, indirect calls e anti-decompiler | [Revisão técnica](docs/STRING_CALL_SECURITY_REVIEW.md) |
| Marcar/verificar o binário final | [Binary Watermarking](docs/BINARY_WATERMARKING.md) |
| Executar regressões | [Testes](docs/TESTS.md) |
| Entender o código | [Índice técnico](docs/README.md) |
| Ver achados e limitações | [Auditoria](docs/PHASE1_AUDIT.md) |

## Recursos principais

- `constenc`, `substitution`, `mba` e `shuffle`: proteção de constantes/operações e reordenação local de instruções independentes. O `mba` inclui `strategy=linear` para identidades lineares em AND/OR/XOR sem ruído runtime.
- `structaccess`: reescreve GEPs diretos de campos de structs como offsets de bytes, sem alterar layout.
- `aliasaccess`: roteia acessos diretos a allocas locais elegíveis por slots de ponteiro.
- `bcf`, `flattening`, `split`: transformações de fluxo de controle.
- `fpart`: extrai loops naturais elegíveis para funções auxiliares. `foutline`: extrai blocos básicos simples para helpers, com elegibilidade restrita e suporte a pointers somente para allocas estáticas no entry block.
- `strenc`: criptografia de strings literais elegíveis.
- `fw`: cria cadeias privadas de wrappers por call site, com configuração independente por função.
- `icall`: resolver runtime privado por função (padrão), cache atômico e tabela legada opcional. `vcall`: despacho virtual com entradas decoy.
- `indbr`, `indgv`: indirecionamento de branches e referências a globais. `fpart` é por função; `fmerge` é global por módulo.
- `vm`: virtualização de funções elegíveis.
- Binary Watermarking: `-obf-watermark` insere mensagens/ASCII art no código compilado, com referência preservada para IDA/Ghidra; `binary_watermark.py` grava metadados pós-link na seção `.xollvm`.

## Toolchains e builds automatizados

O workflow [Build LLVM 21](.github/workflows/build-llvm21.yml) compila a distribuição integrada para Windows x64, Linux x86_64, Linux ARM64 e macOS ARM64.

O workflow [Windows NDK r30](.github/workflows/build-llvm21-win-ndk.yml) compila a distribuição Windows com triple padrão GNU para integração com Android Studio.

[Executar builds LLVM 21](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21.yml) · [Build Windows NDK](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21-win-ndk.yml)

As distribuições host incluem Clang, opt e llvm-objcopy. O build host não gera automaticamente binários Android para todas as ABIs: valide `arm64-v8a`, `armeabi-v7a`, `x86` e `x86_64` separadamente.

## Exemplo de anotação por função

```cpp
#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("constenc(prob=60),substitution(loop=1),fpart(minBlocks=2,minInsts=8)")
int calcular(int n) {
    int total = 0;
    for (int i = 0; i < n; ++i)
        total += (i * 3) ^ 7;
    return total;
}
```

## Watermark visível no código compilado

```bash
clang app.cpp -O2 -mllvm -enable-obfuscation \
  -mllvm -obf-watermark='ARCHAIC | MeuProduto | Build 42' -o app
```

Para mensagens/ASCII art com referência no decompilador, consulte [Binary Watermarking](docs/BINARY_WATERMARKING.md).
## Marcar um binário depois do link

```bash
python3 utils/binary_watermark.py embed build/libapp.so --id "app:1.0.0:build-42"
python3 utils/binary_watermark.py verify build/libapp.so
```

Execute após o link e antes de assinar/empacotar. O watermark é metadado identificador, não assinatura digital nem prova inviolável de autoria.

## Estrutura

- `include/`: interfaces e configurações.
- Arquivos `.cpp`: passes e pipeline.
- `registration/`: registro do plugin.
- `profiles/`: perfis de compilação.
- `utils/`: seletor, testes e ferramentas.
- `.github/workflows/`: CI e builds de toolchain.
- `docs/`: guias e auditorias.

## Boas práticas

1. Comece com `fast` ou `balanced`; aumente a proteção gradualmente.
2. Concentre passes caros em funções críticas.
3. Use `-obf-seed` fixo durante depuração.
4. Ative `-obf-verify` e compare o comportamento antes/depois.
5. Não combine `vm` e `flattening` na mesma função.
6. Ofuscação e watermark não substituem validação no servidor, gestão de segredos ou assinatura digital.

Consulte [LICENSE](LICENSE) e preserve os avisos de terceiros.
