// Assume as interfaces USB de mouse e de teclado (boot protocol) e entrega a leitura ao jogo.
// Enderecos e formatos do kernel 17559, documentados em Xbox360-Series-Controllers-Native.
#include "xsdk/plugin.h"

#define LISTA_DRIVERS 0x801A8048u // lista de drivers USB do kernel
#define DPC_DO_USBD   0x801721D0u // DPC do proprio Usbd
#define DRIVER_WGC    0x80172598u // driver do controle sem fio, usado como modelo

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

// Lido pelo jogo: ele procura as duas "magicas" na memoria do plugin.
typedef struct {
	uint32_t magica1, magica2;
	volatile uint32_t versao, conectado;
	volatile int32_t x, y, roda; // somas acumuladas
	volatile uint32_t botoes;
	volatile uint32_t apertos[3];
} Mouse360;

// Fila de eventos do teclado: cada item e (uso HID) | (1 << 8 se apertou).
// "escrita" conta quantos eventos ja foram escritos; o jogo le a partir do que viu.
typedef struct {
	uint32_t magica1, magica2;
	volatile uint32_t versao, conectado, escrita;
	volatile uint16_t fila[64];
} Teclado360;

__attribute__((used, aligned(16))) static Mouse360 comp = { 0x4D4F5553u, 0x33363021u, 1 };
__attribute__((used, aligned(16))) static Teclado360 tec = { 0x4B455942u, 0x33363021u, 1 };

enum { MOUSE = 0, TECLADO = 1, QTD = 2 };

// Um dispositivo por tipo. O Driver e o primeiro campo.
typedef struct {
	Driver driver;
	Controle ctrl;
	Transfer entrada, fecha_entrada, fecha_ctrl;
	uint8_t buffer[64] __attribute__((aligned(128)));
	uint8_t anterior[8]; // ultimo relatorio do teclado
	// Preenchido pelo combina() e usado pelo adiciona().
	uint8_t ep_end, ep_intervalo, num_interface;
	uint16_t ep_max;
	void *node;
	volatile int saindo, ocupado;
	long abriu_ctrl, abriu_entrada;
	volatile uint32_t erro, recusado;
	uint8_t protocolo; // 2 = mouse, 1 = teclado
} Disp;

static Disp disp[QTD] __attribute__((aligned(128)));
static Dpc dpc;

// Tudo daqui ate ligar() roda no DPC do USB.

static uint32_t combina(Disp *d, const uint8_t *ifd)
{
	if (!ifd || d->ocupado || ifd[5] != 3 || ifd[6] != 1 || ifd[7] != d->protocolo)
		return 0;

	// Procura o endpoint de entrada logo depois do descritor da interface.
	const uint8_t *p = ifd + ifd[0];
	while (p - ifd < 64 && MmIsAddressValid(p + 7) && p[0] >= 2 && p[1] != 4) {
		if (p[1] == 5 && (p[2] & 0x80) && (p[3] & 3) == 3) {
			d->ep_end = p[2];
			d->ep_max = (uint16_t)(p[4] | p[5] << 8);
			d->ep_intervalo = p[6];
			d->num_interface = ifd[2];
			if (d->ep_max == 0 || d->ep_max > sizeof d->buffer)
				break;
			d->ocupado = 1;
			return 1;
		}
		p += p[0];
	}
	d->recusado++;
	return 0;
}

static void enfileira(Disp *d, Transfer *t, void *callback, void *buf, uint32_t tam)
{
	t->buffer = buf;
	t->length = tam;
	t->flags = 1;
	t->callback = callback;
	t->saved_endpoint = t->endpoint;
	usbd.queue(d->node, t);
}

static void evento_tecla(uint32_t uso, uint32_t apertou)
{
	const uint32_t w = tec.escrita;
	tec.fila[w & 63] = (uint16_t)(uso | (apertou << 8));
	__asm__ volatile("lwsync" ::: "memory");
	tec.escrita = w + 1;
}

static void trata_mouse(Disp *d)
{
	const uint8_t *buffer = d->buffer;
	const uint32_t agora = buffer[0] & 7;
	for (int i = 0; i < 3; i++)
		if ((agora & ~comp.botoes) >> i & 1)
			comp.apertos[i]++;
	comp.x += (int8_t)buffer[1];
	comp.y += (int8_t)buffer[2];
	comp.roda += (int8_t)buffer[3];
	comp.botoes = agora;
}

static void trata_teclado(Disp *d)
{
	const uint8_t *novo = d->buffer;
	uint8_t *velho = d->anterior;
	if (novo[2] == 1)
		return; // estouro de teclas (rollover): ignora o relatorio
	// Teclas modificadoras: usos 0xE0..0xE7, um bit cada.
	for (int i = 0; i < 8; i++) {
		const uint32_t n = novo[0] >> i & 1, v = velho[0] >> i & 1;
		if (n != v)
			evento_tecla(0xE0u + (uint32_t)i, n);
	}
	for (int i = 2; i < 8; i++) {
		const uint8_t k = novo[i];
		if (k < 4)
			continue;
		int tinha = 0;
		for (int j = 2; j < 8; j++)
			tinha |= velho[j] == k;
		if (!tinha)
			evento_tecla(k, 1);
	}
	for (int i = 2; i < 8; i++) {
		const uint8_t k = velho[i];
		if (k < 4)
			continue;
		int tem = 0;
		for (int j = 2; j < 8; j++)
			tem |= novo[j] == k;
		if (!tem)
			evento_tecla(k, 0);
	}
	for (int i = 0; i < 8; i++)
		velho[i] = novo[i];
}


// Os callbacks do kernel nao recebem contexto, entao cada dispositivo tem os seus,
// gerados pela macro abaixo. Eles so chamam as funcoes comuns com o Disp certo.
static void *cb_chegou[QTD], *cb_protocolo[QTD], *cb_fechou_entrada[QTD], *cb_fechou_ctrl[QTD];

static void pede_relatorio(Disp *d)
{
	for (int i = 0; i < 8; i++)
		d->buffer[i] = 0;
	enfileira(d, &d->entrada, cb_chegou[d - disp], d->buffer, d->ep_max);
}

static long chegou(Disp *d, long status)
{
	if (d->saindo)
		return 0;
	if (status < 0) {
		d->erro = (uint32_t)status;
		return 0;
	}
	if (d->protocolo == 2)
		trata_mouse(d);
	else
		trata_teclado(d);
	pede_relatorio(d);
	return 0;
}

static long protocolo_ok(Disp *d)
{
	// se o dispositivo recusar, lemos assim mesmo
	if (!d->saindo)
		pede_relatorio(d);
	return 0;
}

static void adiciona(Disp *d, void *node)
{
	d->node = node;
	d->saindo = 0;
	if (d->protocolo == 2)
		comp.conectado = 1;
	else {
		for (int i = 0; i < 8; i++)
			d->anterior[i] = 0;
		tec.conectado = 1;
	}
	usbd.add_done(node, 0);
	d->abriu_ctrl = usbd.open_default(node, &d->ctrl);
	d->abriu_entrada = usbd.open_ep(node, 3 /* interrupt */, d->ep_end, d->ep_max, d->ep_intervalo, &d->entrada);
	if (d->abriu_ctrl < 0 || d->abriu_entrada < 0)
		return;
	d->ctrl.request_type = 0x21;
	d->ctrl.request = 0x0B; // SET_PROTOCOL, valor 0 = boot
	d->ctrl.value = 0;
	d->ctrl.index = (uint16_t)(d->num_interface << 8);
	d->ctrl.length = 0;
	enfileira(d, &d->ctrl.t, cb_protocolo[d - disp], 0, 0);
}

static void terminou(Disp *d)
{
	void *node = d->node;
	d->node = 0;
	d->ocupado = 0;
	usbd.remove_done(node);
}

static long fechou_ctrl(Disp *d)
{
	terminou(d);
	return 0;
}

static void fechar_ctrl(Disp *d)
{
	if (d->abriu_ctrl < 0) {
		terminou(d);
		return;
	}
	d->fecha_ctrl.saved_endpoint = d->ctrl.t.endpoint;
	d->fecha_ctrl.callback = cb_fechou_ctrl[d - disp];
	usbd.close_default(d->node, &d->fecha_ctrl);
}

static long fechou_entrada(Disp *d)
{
	fechar_ctrl(d);
	return 0;
}

static void remove_disp(Disp *d, void *node)
{
	if (node != d->node) {
		usbd.remove_done(node);
		return;
	}
	d->saindo = 1;
	if (d->protocolo == 2) {
		comp.botoes = 0;
		comp.conectado = 0;
	} else {
		// solta tudo o que estava apertado
		for (int i = 0; i < 8; i++)
			d->anterior[i] = 0;
		tec.conectado = 0;
		evento_tecla(0, 0); // uso 0: o jogo trata como "soltar tudo"
	}
	if (d->abriu_entrada < 0) {
		fechar_ctrl(d);
		return;
	}
	d->fecha_entrada.saved_endpoint = d->entrada.endpoint;
	d->fecha_entrada.callback = cb_fechou_entrada[d - disp];
	usbd.close_ep(node, &d->fecha_entrada);
}

#define FUNCOES(i) \
	static uint32_t combina_##i(const uint8_t *ifd, const uint8_t *dev, Driver *self) \
	{ (void)dev; (void)self; return combina(&disp[i], ifd); } \
	static void adiciona_##i(void *node) { adiciona(&disp[i], node); } \
	static void remove_##i(void *node) { remove_disp(&disp[i], node); } \
	static long chegou_##i(Transfer *t, long status) { (void)t; return chegou(&disp[i], status); } \
	static long protocolo_##i(Transfer *t, long status) { (void)t; (void)status; return protocolo_ok(&disp[i]); } \
	static long fechou_entrada_##i(Transfer *t, long status) { (void)t; (void)status; return fechou_entrada(&disp[i]); } \
	static long fechou_ctrl_##i(Transfer *t, long status) { (void)t; (void)status; return fechou_ctrl(&disp[i]); }

FUNCOES(0)
FUNCOES(1)

// Roda no processador do USB, para ninguem mexer na lista ao mesmo tempo.
static void ligar(void *d, void *ctx, void *a1, void *a2)
{
	(void)d; (void)ctx; (void)a1; (void)a2;
	Driver *inicio = (Driver *)LISTA_DRIVERS;
	for (int i = 0; i < QTD; i++) {
		Driver *novo = &disp[i].driver;
		novo->flink = inicio->flink;
		novo->blink = inicio;
		__asm__ volatile("lwsync" ::: "memory");
		inicio->flink->blink = novo;
		inicio->flink = novo;
	}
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

	disp[MOUSE].protocolo = 2;
	disp[TECLADO].protocolo = 1;
	cb_chegou[0] = (void *)chegou_0;           cb_chegou[1] = (void *)chegou_1;
	cb_protocolo[0] = (void *)protocolo_0;     cb_protocolo[1] = (void *)protocolo_1;
	cb_fechou_entrada[0] = (void *)fechou_entrada_0; cb_fechou_entrada[1] = (void *)fechou_entrada_1;
	cb_fechou_ctrl[0] = (void *)fechou_ctrl_0; cb_fechou_ctrl[1] = (void *)fechou_ctrl_1;

	void (*adds[QTD])(void *) = { adiciona_0, adiciona_1 };
	void (*rems[QTD])(void *) = { remove_0, remove_1 };
	uint32_t (*matchs[QTD])(const uint8_t *, const uint8_t *, Driver *) = { combina_0, combina_1 };
	for (int i = 0; i < QTD; i++) {
		disp[i].driver.flags = ler32(DRIVER_WGC + 0x08);
		disp[i].driver.add_device = adds[i];
		disp[i].driver.remove_device = rems[i];
		disp[i].driver.match = matchs[i];
	}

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
		xsdk_plugin_log("mouse360: pronto (mouse e teclado). Conecte-os agora.");
	else
		xsdk_plugin_log("mouse360: kernel diferente do esperado, nada foi alterado.");

	// Nunca retornar: o kernel aponta para o codigo deste plugin.
	uint32_t erro_antes[QTD] = {0}, recusado_antes[QTD] = {0};
	void *node_antes[QTD] = {0};
	static const char *nome[QTD] = { "Mouse", "Teclado" };
	for (;;) {
		for (int i = 0; i < QTD; i++) {
			Disp *d = &disp[i];
			if (d->node != node_antes[i]) {
				node_antes[i] = d->node;
				if (node_antes[i])
					xsdk_plugin_log("%s assumido: ep %02x max %u intervalo %u abriu %08x %08x", nome[i],
						d->ep_end, d->ep_max, d->ep_intervalo, (unsigned)d->abriu_ctrl, (unsigned)d->abriu_entrada);
				else
					xsdk_plugin_log("%s removido.", nome[i]);
			}
			if (d->erro != erro_antes[i]) {
				erro_antes[i] = d->erro;
				xsdk_plugin_log("%s: erro na leitura: %08x", nome[i], (unsigned)erro_antes[i]);
			}
			if (d->recusado != recusado_antes[i]) {
				recusado_antes[i] = d->recusado;
				xsdk_plugin_log("%s visto, mas endpoint nao encontrado.", nome[i]);
			}
		}
		esperar_ms(1000);
	}
}
