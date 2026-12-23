# Arquitetura dos passes de chamadas — Archaic

Este documento diferencia transformação de chamadas, alteração do CFG e
indirecionamento de dados. Os três passes indiretos são independentes e não
compartilham tabelas ou decodificadores.

## Passes

| Pass | Escopo | Transformação | Custo / observação |
|---|---|---|---|
| `fw` | Por função e callsite | Cria wrappers privados entre chamador e destino. | Cada camada é uma chamada real; aumenta tamanho e latência. |
| `icall` | Tabela por módulo ou por função | Converte chamadas diretas elegíveis via tabela embaralhada, decoys e índice ofuscado. `level=2/3` remascara a tabela em runtime. | Loads voláteis e, nos níveis 2/3, um construtor `.init_array`; ignora loops por padrão. |
| `vcall` | Seleção por função | Usa despacho virtual, variação de índice e entradas decoy. | Mais pesado que `icall`; testar com LTO e ABI C++. |
| `indbr` | Por função | Converte branches elegíveis em `indirectbr`. Em ELF de 64 bits o destino sai de uma tabela embaralhada de offsets relativos intra-função ancorados em `@F`. | Altera o CFG; ignora loops por padrão, invalida análises de CFG e requer ponteiros integrais de 64 bits. |
| `indgv` | Por função ou módulo | Redireciona referências elegíveis a globais por tabela embaralhada, decoys e decode por site. | Load volátil + decode não-linear; TLS e usos especiais permanecem diretos. |
| `adec(callTrampoline)` | Por função, dentro do orçamento ADec | Converte `CallInst` elegíveis em chamadas via slot volátil local. | Técnica interna do ADec; não cobre `invoke`. |
| `fpart` | Por função | Extrai uma região de loop para função auxiliar. | Muda fronteiras de função e ABI local; rejeita regiões não suportadas. |
| `fmerge` | Global por módulo | Mescla funções elegíveis em super-funções. | Transformação de módulo; deve rodar antes dos passes por função. |

## Arquitetura dos três passes indiretos

- **`icall`:** tabela embaralhada com decoys e índice ofuscado. `level=1`
  usa encoding relativo estático; `level=2/3` preenchem a tabela no
  construtor e aplicam máscara de runtime. `external=include` resolve
  imports no construtor. Isto não remove o símbolo importado do dynsym/PLT.
- **`indbr`:** em ELF de 64 bits, cada destino é recuperado por load volátil
  de uma tabela embaralhada de offsets relativos `(blockaddress - @F) + salt`,
  com decoys e, em `level>=2`, máscara runtime via `.init_array`. O corpo da
  função não materializa `blockaddress`. EH/funclets, blocos inalcançáveis e
  destinos `unreachable` são ignorados; arestas críticas são divididas quando
  possível. Alvos não-ELF conservam o decode em célula `alloca`.
- **`indgv`:** usa tabela embaralhada com decoys, índice MBA e decode
  não-linear por site. `level>=2` inicializa/remascara a tabela em
  `.init_array`. `scope=module` compartilha a tabela. ConstantExpr aninhadas
  e agregados suportados são materializados; aliases, EH e opcodes não
  suportados permanecem diretos.

Os três passes não usam `EncryptedPtrTable`. `indbr` rejeita `scope=module`.
`icall` aceita `scope=module` (padrão) e `scope=function`. `indgv` aceita
`scope=function` e `scope=module`. Os parâmetros legados `mode` e `cache`
não selecionam backends; em `indbr`/`indgv` emitem aviso de deprecação.

## Como escolher

- **Encaminhamento:** `fw(prob=25,depth=1)`.
- **Chamadas indiretas:** `icall(prob=60)`.
- **Despacho virtual:** `vcall(prob=25,indexStrength=2,addDecoyEntries=1)`.
- **Combinação moderada:** `fw(prob=15,depth=1),icall(prob=40)`. O wrapper
  gerado não é reprocessado recursivamente.
- **Proteção de CFG:** combine `indbr` ou `flattening` conforme as regras de
  compatibilidade. `indbr` não substitui `icall`.

## Política de escopo

1. `-obf-default` define um perfil padrão para funções elegíveis da unidade.
2. Uma anotação `obf:` pode ativar ou sobrescrever parâmetros de um pass
   somente naquela função.
3. `fw`, `fpart`, `icall`, `vcall`, `indbr` e `indgv` são passes de
   função; seleção, orçamento e estruturas locais são independentes por função.
4. `scope=module` é rejeitado por `indbr`. `icall` usa `scope=module` por
   padrão e aceita `scope=function`. `indgv` aceita `scope=function` e
   `scope=module`. `loops=skip` é o padrão para `indbr` e `icall`;
   `loops=include` permite os candidatos em loops.
5. `strenc`, `aes_stub` e `fmerge` são passes de módulo.

## Técnicas externas pesquisadas

O Hikari documenta `fw` (FunctionWrapper), que insere funções intermediárias
nos callsites. O Archaic tem implementação por função com limites de ABI e
parâmetros próprios. Referência: [Hikari FunctionWrapper.cpp](https://github.com/HikariObfuscator/Core/blob/master/FunctionWrapper.cpp).

O Hikari também possui `fco` (FunctionCallObfuscate), que substitui referências
a funções por resolução via `dlopen`/`dlsym` e configuração externa de nomes.
**O Archaic não implementa essa forma de mascaramento de imports.** Ela altera
a resolução de dependências em runtime e pode falhar por visibilidade de
símbolos e namespaces do linker Android. O Archaic mantém chamadas externas e
imports explícitos. Referência: [Hikari FunctionCallObfuscate](https://github.com/HikariObfuscator/Hikari/wiki/FunctionCallObfuscate).

O Polaris documenta `indcall` e `indbr`; no Archaic, as funções equivalentes
são `icall` e `indbr`, com regras próprias para PIC e EH.
Referência: [Polaris-Obfuscator](https://github.com/obf-compiler/Polaris-Obfuscator-2).

## Validação necessária

A presença do pass e dos padrões no LLVM IR não prova que todos os alvos Android
funcionam. Validar no mínimo:

- LLVM 21.1.8 / NDK r30, AArch64 Android.
- Chamadas C/C++, retorno de ponteiros, structs, `sret`, `byval`,
  `signext` e `zeroext`.
- `invoke` com exceções C++ e unwind.
- Imports externos e símbolos ELF default-visible, hidden e protected.
- `-O0`, `-O2`, LTO e builds PIC de shared libraries.
- Tamanho do ELF, relocations, latência e comportamento multithread.

A build de teste e os smoke tests automatizados não substituem os testes de
runtime no dispositivo Android.
