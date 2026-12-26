// Teste 1: so prova que o plugin carrega, gravando um log no pendrive.
#include "xsdk/plugin.h"

static void esperar(int segundos)
{
	// Negativo = tempo relativo, em unidades de 100 ns.
	const int64_t intervalo = -10000000LL * segundos;
	KeDelayExecutionThread(KERNEL_MODE, 0, &intervalo);
}

void plugin_main(HANDLE module)
{
	(void)module;
	xsdk_plugin_log_open("\\Device\\Mass0\\mouse360.log");

	for (int i = 1; i <= 12; i++) {
		xsdk_plugin_log("Plugin carregado (%d)", i);
		esperar(5);
	}
	for (;;)
		esperar(60);
}
