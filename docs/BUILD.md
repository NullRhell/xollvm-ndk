# Compilar o xOLLVM

Este guia descreve os caminhos de compilação existentes neste repositório. A referência de desenvolvimento da branch Archaic é **LLVM 21.1.8**.

## 1. Qual build usar?

| Necessidade | Caminho |
|---|---|
| Testar passes com opt no Linux | Plugin Obfuscator.so compilado contra LLVM 21.1.8 |
| Usar Clang integrado ao Android NDK r30 no Windows | Workflow Windows com extensão estática |
| Compilar/testar IR no telefone Android | Plugin nativo do Termux, com LLVM compatível |
| Toolchain completo LLVM 21.1.8 | Workflow multiplataforma: Windows x64, Linux x86_64 e macOS ARM64 |
| Toolchain Android NDK r30 no Windows | Workflow Windows dedicado com triple GNU para compatibilidade com Android Studio |
| Plugin para Linux/macOS | Artefatos separados gerados pelo workflow multiplataforma |
| Criar toolchain para outra plataforma/ABI | Exige build dedicada e validação própria |

## 2. Pré-requisitos do plugin LLVM 21.1.8

No Ubuntu 24.04, instale CMake, Ninja, Python 3 e os pacotes LLVM/Clang:

~~~bash
sudo apt-get update
sudo apt-get install -y wget cmake ninja-build python3
wget -qO llvm.sh https://apt.llvm.org/llvm.sh
chmod +x llvm.sh
sudo ./llvm.sh 21
sudo apt-get install -y llvm-21-dev clang-21
~~~

Confirme a versão:

~~~bash
llvm-config-21 --version
clang-21 --version
opt-21 --version
~~~

O CI verifica se llvm-config-21 --version retorna exatamente 21.1.8. Compile o plugin contra a mesma versão de LLVM que será usada para carregá-lo.

## 3. Compilar o plugin no Linux

Na raiz do repositório:

~~~bash
cmake -S . -B build -G Ninja \
  -DLLVM_DIR="$(llvm-config-21 --cmakedir)" \
  -DCMAKE_C_COMPILER=clang-21 \
  -DCMAKE_CXX_COMPILER=clang++-21 \
  -DCMAKE_BUILD_TYPE=Release

cmake --build build --target Obfuscator -- -j2
~~~

O artefato esperado é:

~~~text
build/Obfuscator.so
~~~

### Smoke test

~~~bash
cat > teste.c <<'EOF'
__attribute__((annotate("obf: constenc(prob=50),substitution(loop=1)")))
int calcular(int x) {
    int total = 0;
    for (int i = 0; i < x; ++i)
        total += (i * 3) ^ 7;
    return total;
}
EOF

clang-21 -O0 -emit-llvm -S teste.c -o teste.ll
opt-21 -load-pass-plugin=./build/Obfuscator.so \
  -passes=obfuscation -obf-verify \
  -S teste.ll -o teste.obf.ll
opt-21 -passes=verify teste.obf.ll -disable-output
~~~

### Testar Function Partitioning

~~~bash
cat > fpart.c <<'EOF'
__attribute__((annotate("obf: fpart(minBlocks=2,minInsts=1,maxBlocks=32,maxInsts=1000)")))
int alvo(int n) {
    int value = 0;
    for (int i = 0; i < n; ++i)
        value += (i & 1) ? i * 3 + 1 : i + 7;
    return value;
}
EOF

clang-21 -O0 -emit-llvm -S fpart.c -o fpart.ll
opt-21 -load-pass-plugin=./build/Obfuscator.so \
  -passes=obfuscation -obf-verify \
  -S fpart.ll -o fpart.obf.ll
grep -n 'alvo.fpart' fpart.obf.ll
opt-21 -passes=verify fpart.obf.ll -disable-output
~~~

O helper só é criado quando um loop passa nos critérios de elegibilidade e nos limites. A ausência do helper pode ser uma decisão conservadora do passe. Consulte [Function Partitioning](FUNCTION_PARTITIONING.md).

## 4. Android NDK r30 no Windows

Para integrar o passe ao Clang do NDK, use o workflow [build-llvm21-win-ndk.yml](../.github/workflows/build-llvm21-win-ndk.yml), que compila a extensão estática no toolchain Windows.

1. Abra a aba Actions do repositório.
2. Execute o workflow de build Windows/NDK na branch desejada.
3. Baixe o artefato da execução concluída.
4. Extraia para uma cópia do NDK r30, mantendo o original como backup.
5. Configure o projeto Android para usar a cópia por meio de ndkPath.
6. Remova a pasta .cxx do projeto antes da primeira compilação.

Exemplo em Gradle Kotlin:

~~~kotlin
android {
    ndkPath = "C:/ndk/xollvm-ndk-r30/android-ndk-r30"
}
~~~

Exemplo no CMake:

~~~cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=constenc(prob=50),substitution(loop=1)"
)
~~~

**Atenção:** a compilação do toolchain Windows não prova que todas as ABIs Android, projetos CMake ou combinações de passes funcionem. Valide cada ABI usada no aplicativo e execute testes funcionais do APK e das bibliotecas .so.

## 5. Compilar no Termux (Android ARM64)

O Termux executa em Android/Bionic. Um plugin compilado para Linux/glibc não é um substituto para um plugin nativo do Termux.

~~~bash
pkg update
pkg install clang llvm cmake ninja python git
llvm-config --version
~~~

A versão de llvm-config deve corresponder à versão com a qual o plugin será carregado. Para usar o script incluído:

~~~bash
git clone https://github.com/YanRhell/xollvm-ndk.git
cd xollvm-ndk
bash scripts/build-termux.sh
~~~

O script salva os resultados em dist/termux-aarch64/. Esse caminho serve para testar e transformar LLVM IR com o LLVM instalado no Termux; não gera um NDK completo nem substitui automaticamente o compilador do Android Studio.

## 6. Problemas comuns

| Sintoma | Verificação |
|---|---|
| Plugin não carrega | Confira versão do opt, versão do plugin, arquitetura e caminho. |
| Símbolos duplicados ao carregar | Não vincule uma segunda cópia estática de LLVM ao plugin carregável. |
| aes_stub_bc.inc ausente | Reconfigure o CMake e confira a geração do alvo aes_stub_inc. |
| CMake Android não encaminha -mllvm | Use um item SHELL:-mllvm <opção> separado por flag. |
| fpart não cria helper | Confira preheader/latch, limites e exclusões de EH, varargs, musttail, callbr, indirectbr e alloca dentro da região. |
| Build Windows consome muita memória | Use o workflow mantido e limite jobs de link; não eleve o paralelismo sem medir a RAM. |

## 7. O que registrar na validação

Registre commit SHA, versão LLVM, sistema operacional, compilador host, comando CMake, target, ABI, workflow/run e resultado. Diferencie compilação, verificação de IR, teste de runtime e benchmark. Não marque uma etapa como validada se não foi executada.
