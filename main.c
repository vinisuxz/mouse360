// Teste 2: so OBSERVA os dispositivos USB que o kernel oferece. Nao assume nenhum deles.
// Enderecos e formatos do kernel 17559, documentados em Xbox360-Series-Controllers-Native.
#include "xsdk/plugin.h"

#define LISTA_DRIVERS 0x801A8048u // lista de drivers USB do kernel
#define DPC_DO_USBD   0x801721D0u // DPC do proprio Usbd
#define DRIVER_WGC    0x80172598u // driver do controle sem fio, usado como modelo
#define MAX_VISTOS    32

typedef struct Driver {
	struct Driver *flink, *blink;
	uint32_t flags;
	void (*add_device)(void *node);
	void (*remove_device)(void *node);
	uint32_t (*match)(const uint8_t *ifdesc, const uint8_t *devdesc, struct Driver *self);
	void (*after_add)(void *node, uint32_t one, void *ctx);
} Driver;

typedef struct {
	uint16_t type;
	uint8_t inserted, target_processor;
	void *flink, *blink, *routine, *context, *arg1, *arg2;
} Dpc;

typedef struct {
	uint16_t vid, pid;
	uint8_t interface, classe, subclasse, protocolo;
} Visto;

static Driver driver;
static Dpc dpc;
static Visto vistos[MAX_VISTOS];
static volatile uint32_t total;

// Roda no DPC do USB: nao pode gravar arquivo aqui, so anota.
static uint32_t combina(const uint8_t *ifd, const uint8_t *dev, Driver *self)
{
	(void)self;
	uint32_t n = total;
	if (ifd && dev && n < MAX_VISTOS) {
		Visto *v = &vistos[n];
		v->vid = (uint16_t)(dev[8] | dev[9] << 8);
		v->pid = (uint16_t)(dev[10] | dev[11] << 8);
		v->interface = ifd[2];
		v->classe = ifd[5];
		v->subclasse = ifd[6];
		v->protocolo = ifd[7];
		__asm__ volatile("lwsync" ::: "memory");
		total = n + 1;
	}
	return 0; // 0 = "nao e meu"
}

// Nunca devem ser chamadas, porque combina() sempre recusa.
static void adiciona(void *node) { (void)node; }
static void remove_disp(void *node) { (void)node; }

// Roda no processador do USB, para ninguem mexer na lista ao mesmo tempo.
static void ligar(void *d, void *ctx, void *a1, void *a2)
{
	(void)d; (void)ctx; (void)a1; (void)a2;
	Driver *inicio = (Driver *)LISTA_DRIVERS;
	driver.flink = inicio->flink;
	driver.blink = inicio;
	__asm__ volatile("lwsync" ::: "memory");
	inicio->flink->blink = &driver;
	inicio->flink = &driver;
}

static uint32_t ler32(uint32_t endereco) { return *(volatile uint32_t *)endereco; }

static void esperar_ms(int ms)
{
	const int64_t intervalo = -10000LL * ms;
	KeDelayExecutionThread(KERNEL_MODE, 0, &intervalo);
}

static int registrar(void)
{
	// So continua se o kernel for exatamente o esperado.
	if (ler32(0x800D6184) != 0x3D60801B || ler32(0x800D618C) != 0x3BCB8048 ||
	    ler32(DRIVER_WGC + 0x0C) != 0x800F3400 || *(volatile uint16_t *)DPC_DO_USBD != 0x0013)
		return 0;

	HANDLE kernel;
	void *iniciar = 0, *inserir = 0;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0)
		return 0;
	XexGetProcedureAddress(kernel, 0x6F, &iniciar); // KeInitializeDpc
	XexGetProcedureAddress(kernel, 0x7B, &inserir); // KeInsertQueueDpc
	if (!iniciar || !inserir)
		return 0;

	driver.flags = ler32(DRIVER_WGC + 0x08);
	driver.add_device = adiciona;
	driver.remove_device = remove_disp;
	driver.match = combina;

	((void (*)(Dpc *, void *, void *))iniciar)(&dpc, (void *)ligar, 0);
	dpc.target_processor = *(volatile uint8_t *)(DPC_DO_USBD + 3);
	((uint32_t (*)(Dpc *, void *, void *))inserir)(&dpc, 0, 0);
	return 1;
}

void plugin_main(HANDLE module)
{
	(void)module;
	xsdk_plugin_log_open("\\Device\\Mass0\\mouse360.log");
	esperar_ms(15000);

	if (registrar())
		xsdk_plugin_log("Teste 2: pronto. Conecte o mouse agora.");
	else
		xsdk_plugin_log("Teste 2: kernel diferente do esperado, nada foi alterado.");

	// Nunca retornar: o kernel aponta para o codigo deste plugin.
	uint32_t gravados = 0;
	for (;;) {
		while (gravados < total) {
			__asm__ volatile("lwsync" ::: "memory");
			const Visto *v = &vistos[gravados++];
			xsdk_plugin_log("USB %04x:%04x interface %u classe %u sub %u protocolo %u%s",
				v->vid, v->pid, v->interface, v->classe, v->subclasse, v->protocolo,
				v->classe == 3 && v->protocolo == 2 ? "  <-- MOUSE" : "");
		}
		esperar_ms(500);
	}
}
