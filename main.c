// Teste 3: assume a interface de mouse (boot protocol) e le o movimento.
// Enderecos e formatos do kernel 17559, documentados em Xbox360-Series-Controllers-Native.
#include "xsdk/plugin.h"

#define LISTA_DRIVERS 0x801A8048u // lista de drivers USB do kernel
#define DPC_DO_USBD   0x801721D0u // DPC do proprio Usbd
#define DRIVER_WGC    0x80172598u // driver do controle sem fio, usado como modelo
#define MAX_AMOSTRAS  40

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

// Transferencia USB, no formato do kernel.
typedef struct {
	uint32_t endpoint;
	void *callback;
	uint32_t saved_endpoint, cancel_link;
	uint8_t flags, state, controller_index, endpoint_index;
	void *buffer;
	uint32_t length;
} Transfer;

typedef struct {
	Transfer t;
	uint8_t reservado[4];
	uint8_t request_type, request;
	uint16_t value, index, length; // bytes invertidos (little-endian)
} Controle;

static struct {
	void (*add_done)(void *node, long status);                                  // 740
	long (*open_default)(void *node, Controle *t);                              // 746
	long (*open_ep)(void *node, int tipo, int end, int max, int intervalo, Transfer *t); // 747
	void (*queue)(void *node, void *t);                                         // 748
	void (*close_default)(void *node, void *t);                                 // 749
	void (*close_ep)(void *node, void *t);                                      // 750
	void (*remove_done)(void *node);                                            // 751
} usbd;

static Driver driver;
static Dpc dpc;
static Controle ctrl;
static Transfer entrada, fecha_entrada, fecha_ctrl;
static uint8_t buffer[64] __attribute__((aligned(128)));

// Preenchido pelo combina() e usado pelo adiciona().
static uint8_t ep_end, ep_intervalo, num_interface;
static uint16_t ep_max;

static void *mouse_node;
static volatile int saindo, ocupado;
static long abriu_ctrl, abriu_entrada;

// Para o log.
static volatile uint32_t relatorios, amostras, erro, recusado;
static uint8_t amostra[MAX_AMOSTRAS][8];
static volatile int32_t soma_x, soma_y;
static volatile uint8_t botoes;

// Tudo daqui ate ligar() roda no DPC do USB.

static uint32_t combina(const uint8_t *ifd, const uint8_t *dev, Driver *self)
{
	(void)self; (void)dev;
	if (!ifd || ocupado || ifd[5] != 3 || ifd[6] != 1 || ifd[7] != 2)
		return 0; // so mouse

	// Procura o endpoint de entrada logo depois do descritor da interface.
	const uint8_t *p = ifd + ifd[0];
	while (p - ifd < 64 && MmIsAddressValid(p + 7) && p[0] >= 2 && p[1] != 4) {
		if (p[1] == 5 && (p[2] & 0x80) && (p[3] & 3) == 3) {
			ep_end = p[2];
			ep_max = (uint16_t)(p[4] | p[5] << 8);
			ep_intervalo = p[6];
			num_interface = ifd[2];
			if (ep_max == 0 || ep_max > sizeof buffer)
				break;
			ocupado = 1;
			return 1;
		}
		p += p[0];
	}
	recusado++;
	return 0;
}

static void enfileira(Transfer *t, void *callback, void *buf, uint32_t tam)
{
	t->buffer = buf;
	t->length = tam;
	t->flags = 1;
	t->callback = callback;
	t->saved_endpoint = t->endpoint;
	usbd.queue(mouse_node, t);
}

static long chegou(Transfer *t, long status);

static void pede_relatorio(void)
{
	for (int i = 0; i < 8; i++)
		buffer[i] = 0;
	enfileira(&entrada, (void *)chegou, buffer, ep_max);
}

static long chegou(Transfer *t, long status)
{
	(void)t;
	if (saindo)
		return 0;
	if (status < 0) {
		erro = (uint32_t)status;
		return 0;
	}
	botoes = buffer[0];
	soma_x += (int8_t)buffer[1];
	soma_y += (int8_t)buffer[2];
	relatorios++;
	if (amostras < MAX_AMOSTRAS) {
		for (int i = 0; i < 8; i++)
			amostra[amostras][i] = buffer[i];
		__asm__ volatile("lwsync" ::: "memory");
		amostras++;
	}
	pede_relatorio();
	return 0;
}

static long protocolo_ok(Transfer *t, long status)
{
	(void)t; (void)status; // se o mouse recusar, lemos assim mesmo
	if (!saindo)
		pede_relatorio();
	return 0;
}

static void adiciona(void *node)
{
	mouse_node = node;
	saindo = 0;
	usbd.add_done(node, 0);
	abriu_ctrl = usbd.open_default(node, &ctrl);
	abriu_entrada = usbd.open_ep(node, 3 /* interrupt */, ep_end, ep_max, ep_intervalo, &entrada);
	if (abriu_ctrl < 0 || abriu_entrada < 0)
		return;
	ctrl.request_type = 0x21;
	ctrl.request = 0x0B; // SET_PROTOCOL, valor 0 = boot
	ctrl.value = 0;
	ctrl.index = (uint16_t)(num_interface << 8);
	ctrl.length = 0;
	enfileira(&ctrl.t, (void *)protocolo_ok, 0, 0);
}

static void terminou(void)
{
	void *node = mouse_node;
	mouse_node = 0;
	ocupado = 0;
	usbd.remove_done(node);
}

static long fechou_ctrl(Transfer *t, long status)
{
	(void)t; (void)status;
	terminou();
	return 0;
}

static void fechar_ctrl(void)
{
	if (abriu_ctrl < 0) {
		terminou();
		return;
	}
	fecha_ctrl.saved_endpoint = ctrl.t.endpoint;
	fecha_ctrl.callback = (void *)fechou_ctrl;
	usbd.close_default(mouse_node, &fecha_ctrl);
}

static long fechou_entrada(Transfer *t, long status)
{
	(void)t; (void)status;
	fechar_ctrl();
	return 0;
}

static void remove_disp(void *node)
{
	if (node != mouse_node) {
		usbd.remove_done(node);
		return;
	}
	saindo = 1;
	if (abriu_entrada < 0) {
		fechar_ctrl();
		return;
	}
	fecha_entrada.saved_endpoint = entrada.endpoint;
	fecha_entrada.callback = (void *)fechou_entrada;
	usbd.close_ep(node, &fecha_entrada);
}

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

	void **funcoes[] = { (void **)&usbd.add_done, (void **)&usbd.open_default, (void **)&usbd.open_ep,
		(void **)&usbd.queue, (void **)&usbd.close_default, (void **)&usbd.close_ep, (void **)&usbd.remove_done };
	const int ordinais[] = { 740, 746, 747, 748, 749, 750, 751 };
	for (int i = 0; i < 7; i++) {
		*funcoes[i] = 0;
		XexGetProcedureAddress(kernel, ordinais[i], funcoes[i]);
		if (!*funcoes[i])
			return 0;
	}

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
		xsdk_plugin_log("Teste 3: pronto. Conecte o mouse agora.");
	else
		xsdk_plugin_log("Teste 3: kernel diferente do esperado, nada foi alterado.");

	// Nunca retornar: o kernel aponta para o codigo deste plugin.
	uint32_t gravadas = 0, ultimo = 0, erro_antes = 0, recusado_antes = 0;
	void *node_antes = 0;
	for (;;) {
		if (mouse_node != node_antes) {
			node_antes = mouse_node;
			if (node_antes)
				xsdk_plugin_log("Mouse assumido: ep %02x max %u intervalo %u abriu %08x %08x",
					ep_end, ep_max, ep_intervalo, (unsigned)abriu_ctrl, (unsigned)abriu_entrada);
			else
				xsdk_plugin_log("Mouse removido.");
		}
		while (gravadas < amostras) {
			const uint8_t *r = amostra[gravadas++];
			xsdk_plugin_log("bytes %02x %02x %02x %02x %02x %02x %02x %02x",
				r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
		}
		if (relatorios != ultimo) {
			ultimo = relatorios;
			xsdk_plugin_log("total %u  x %d  y %d  botoes %u",
				(unsigned)ultimo, (int)soma_x, (int)soma_y, botoes);
		}
		if (erro != erro_antes) {
			erro_antes = erro;
			xsdk_plugin_log("Erro na leitura: %08x", (unsigned)erro_antes);
		}
		if (recusado != recusado_antes) {
			recusado_antes = recusado;
			xsdk_plugin_log("Mouse visto, mas endpoint nao encontrado.");
		}
		esperar_ms(1000);
	}
}
