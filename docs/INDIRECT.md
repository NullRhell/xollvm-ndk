# Passes indiretos — Archaic

`indbr`, `icall` e `indgv` são implementações independentes. Nenhum deles
inclui ou utiliza `EncryptedPtrTable`. `indbr` e `indgv` não compartilham
tabelas com `icall`. Os três não usam `dlopen`/`dlsym`.

## indbr — branches indiretos

Transforma branches condicionais/incondicionais elegíveis em `indirectbr`.

Em alvos ELF de 64 bits o destino não é materializado com `blockaddress` no
corpo da função. Cada função recebe uma tabela embaralhada `.obf.indbr.t.*`
com offsets relativos intra-função:

1. A âncora é o próprio `@F`. Cada entrada real guarda
   `(ptrtoint blockaddress(@F, %BB) - ptrtoint @F) + salt`, uma diferença
   intra-seção que o assembler resolve sem relocação de bloco.
2. Slots decoy recebem inteiros aleatórios de 64 bits; a ordem dos slots é
   embaralhada.
3. Um construtor `.init_array` aplica XOR por slot e, em `level>=2`, uma
   máscara runtime. `level=3` acrescenta rotate e índice MBA. Com
   `stateful=1` (padrão em `level=3`) cada slot também é chaveado pelo
   estado runtime encadeado `s` do bloco de origem.
4. O corpo de `@F` faz `load volatile` da tabela, decodifica o offset, soma
   `ptrtoint @F` e salta com `indirectbr`. Os loads voláteis impedem que
   `-O2` reconstrua um `blockaddress` direto.
5. A lista de sucessores do `indirectbr` continua a citar os blocos, como o
   IR exige; isso não emite `ADRP+ADD` para esses rótulos no código da função.

Alvos não-ELF mantêm o fallback de célula `alloca i64` com decode volátil
por site, porque a diferença de rótulos intra-função não é portável fora de
ELF.

O salt e a máscara são ofuscação, não criptografia.

Elegibilidade e segurança:
- Requer ponteiros integrais de 64 bits no address space 0.
- Rejeita origem/destino em EH/funclet, terminadores EH explícitos, destinos
  terminados em `unreachable` e blocos sem nó na `DominatorTree`.
- Critical edges são divididas antes da conversão quando possível.
- Qualquer alteração de CFG invalida as análises: o pass retorna
  `PreservedAnalyses::none()`, inclusive quando uma divisão parcial não é seguida
  de conversão.
- Por padrão, branches dentro de loops são ignorados para reduzir custo em
  caminhos potencialmente quentes. `loops=include` permite incluí-los.
- `scope=module` não é suportado.

Exemplo: `indbr(prob=70,maxSites=16,loops=skip)`.

## icall — chamadas indiretas

Converte `CallInst` e `InvokeInst` diretas elegíveis em chamadas indiretas.
Os destinos reais e decoys entram numa tabela `i64` embaralhada. O callsite
calcula o índice com MBA, constantes partidas e um zero opaco, lê a entrada
com load `volatile` e decodifica o endereço. Não há células 1:1 `.x/.y/.k`
por callsite.

Níveis:
- `level=1`: construtor preenche a tabela com encodings XOR/afim/rotação por
  slot, sem máscara ASLR; o decode varia por callsite.
- `level=2` (padrão quando `level` é omitido): tabela gravável em `.data`,
  construtor `.init_array`, máscara derivada em runtime (stack/ASLR + endereço
  da tabela + constantes de build) e transforms não lineares.
- `level=3`: acrescenta tabela secundária de índices e um dispatcher privado
  `obf-generated`, com MBA mais forte no token/índice.

`scope=module` (padrão) compartilha a tabela no módulo; `scope=function`
emite uma tabela por caller. Decoys vêm de outras funções definidas ou de
stubs dummy. Builds com `-obf-seed` / `-obf-deterministic` permanecem
reproduzíveis porque layout, variantes e chaves saem do RNG do pass.

`external=include` materializa o endereço runtime do import no construtor
(GOT/PLT), nunca como relocação `PREL64` estática. `external=skip` continua
o padrão. O construtor não chama libc, para builds freestanding/NDK.

Elegibilidade e preservação:
- Requer ponteiros integrais de 64 bits, address space 0 e target ELF; funções `naked` são ignoradas.
- Destinos definidos: linkage local ou visibilidade ELF não-default.
  `local=true` inclui default-visible só quando o símbolo é `dso_local`.
- Imports só com `external=include`. Isso não remove o nome do dynsym/PLT.
- Ignora varargs, intrinsics, helpers gerados, chamadas já indiretas,
  `musttail`, `callbr` e inline assembly.
- Modifica somente o called operand do `CallBase`; o objeto original mantém
  calling convention, atributos (`sret`, `byval`, `signext`, `zeroext`),
  operand bundles, debug metadata e edges normal/unwind de `invoke`.
- Por padrão, ignora callsites dentro de loops. `loops=include` permite
  incluí-los.
- `maxSites=N` limita callsites por função.
- Os parâmetros legados `mode` e `cache` não selecionam backends.

A tabela, o construtor e a ausência de `TEXTREL` precisam ser validados com o
`lld` do NDK r30 (`-z defs`, PIC/PIE, LTO). Máscaras e chaves são ofuscação,
não criptografia.

## indgv — referências indiretas a globais

O pass substitui referências elegíveis por lookup em uma tabela embaralhada
com entradas decoy, índice ofuscado por MBA/afim e decodificação não-linear
variada por site (XOR, rotate, afim ou multiplicador ímpar módulo 2^64).

- `level=1`: tabela de ponteiros em tempo de compilação, decode leve por site.
- `level=2` (padrão quando `level` é omitido): tabela `i64` mascarada,
  preenchida por construtor `.init_array`.
- `level=3`: decode multiestágio e MBA mais forte no índice.
- `scope=function`: uma tabela por função.
- `scope=module`: uma tabela compartilhada no módulo.

Materialização:
- Referências diretas a `GlobalVariable` em instruções são substituídas por
  lookup na tabela com decode por site.
- `ConstantExpr` aninhadas e constantes agregadas (arrays, structs e vetores
  fixos) são percorridas e materializadas quando os opcodes e o ponto de
  inserção são suportados.
- PHI operands são resolvidos no predecessor correspondente, antes do
  terminador, para que o valor domine a aresta.
- A tabela é criada somente quando existe pelo menos uma referência que
  pode ser reescrita.

Limitações intencionais:
- Funções `naked`, TLS, address spaces não-zero, appending globals, metadata/seções especiais,
  globais pertencentes a outros passes e tipos não suportados permanecem diretos.
- Aliases e usos em initializers de outras globais são module-level e não são
  reescritos por este pass de função; referências através desses aliases podem
  permanecer diretas.
- EH/funclets, inline assembly, terminadores especiais e constant expressions
  com opcode não suportado permanecem diretos.
- Loads da tabela e da máscara runtime são `volatile`, para impedir que o
  otimizador reconstrua a referência direta.
- Helpers extraídos por `outline`/`fpart`/`foutline` herdam a config do pai e
  recebem `indgv`/`icall` imediatamente, para que loads/stores/comparações de
  globais como `g_unityHandle` não permaneçam diretos no helper.
- O construtor `.init_array` carrega alvos de uma tabela privada em vez de
  materializar `@Target` com ADRP/ADD, e mistura a chave com um valor volátil
  derivado da pilha.

Exemplo: `indgv(prob=80,maxSites=24)`.

## Opções compartilhadas

| Opção | Comportamento |
|---|---|
| `prob=0..100` | Probabilidade de seleção. |
| `maxSites=N` | Limite por função: branches/calls/globais conforme o pass. |
| `level=1` | Defaults: probabilidade 40, limite 16. |
| `level=2` | Defaults: probabilidade 70, limite 64. |
| `level=3` | Defaults: probabilidade 100, sem limite. |
| `loops=skip` | Padrão de `indbr` e `icall`: ignora blocos dentro de loops. |
| `loops=include` | Permite transformar candidatos dentro de loops. |
| `local=true` (`icall`) | Inclui destinos default-visible somente quando LLVM marca o símbolo como `dso_local`; não força símbolos preemptíveis/importados. |
| `scope=module` | Rejeitado por `indbr`. Em `icall`, compartilha a tabela no módulo (padrão). Em `indgv`, compartilha uma tabela no módulo. |
| `scope=function` | Em `icall`, emite uma tabela independente por caller. Em `indgv`, uma tabela por função (padrão). |
| `external=include` (`icall`) | Converte imports; o construtor grava o endereço runtime na tabela. |
| `level=1..3` | Seleciona a força do decode em `icall`/`indgv`/`indbr`, além dos presets de `prob`/`maxSites`. |
| `mode` / `cache` | Deprecados em `indbr`/`indgv`: emitem aviso e não alteram o backend. Em `icall` são ignorados. |

## Validação necessária

### IR / verifier

```bash
opt -passes=obfuscation -S input.ll -o obf.ll -obf-seed=1 -obf-verbose
opt -passes=verify obf.ll -disable-output
opt -passes='default<O2>' obf.ll -S -o obf.o2.ll
opt -passes=verify obf.o2.ll -disable-output
```

### AArch64 ELF PIC / shared object

Use o clang e o lld fornecidos pelo NDK r30 (não um linker host genérico):

```bash
NDK_LLVM="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
"$NDK_LLVM/clang" --target=aarch64-linux-android24 -O0 -fPIC -c obf.ll -o obf.o
"$NDK_LLVM/clang" --target=aarch64-linux-android24 -shared obf.o \
  -Wl,-z,defs -Wl,-z,text -o libobf.so
"$NDK_LLVM/llvm-readelf" -rW libobf.so
"$NDK_LLVM/llvm-readelf" -dW libobf.so
"$NDK_LLVM/llvm-objdump" -dr libobf.so
```

Repetir com `-O2`, LTO e ThinLTO, e verificar ausência de `TEXTREL`,
relocações dinâmicas inesperadas e símbolos indefinidos. Para `icall`,
confirmar ausência de `TEXTREL`, presença do construtor em `.init_array` nos
níveis 2/3, e que a tabela não contém ponteiros de função em claro. No
`level=1`, as entradas relativas devem aparecer como relocações suportadas
pelo lld da versão usada, sem células 1:1 por callsite.

### Casos de regressão obrigatórios

- `indbr`: diamonds com PHI, critical edges, branches condicionais e
  incondicionais, blocos inalcançáveis, loops quentes, landingpad/catchpad/
  cleanuppad e destinos `unreachable`.
- `icall`: `call` e `invoke`; local/hidden/protected/default-visible;
  imports, COMDAT/linkonce_odr, LTO/ThinLTO; ABI com `sret`, `byval`,
  `signext`, `zeroext`, operand bundles e exceções C++.
- `indgv`: load/store de escalares e arrays, struct/array constants,
  GEP/bitcast/ptrtoint aninhados, PHIs com múltiplos predecessores,
  aliases, TLS, address spaces, atomic/volatile, inline asm e EH.
- Todos: comparar execução baseline e ofuscada; medir tamanho do ELF,
  número de relocations, custo por chamada/acesso e pressão de registradores.

Os smoke tests do pipeline não substituem esses testes de link e runtime no
dispositivo Android.
