/* Compile with the same PJSIP/libubus dependencies as sip_consumer.c, plus
 * -fsanitize=address.  The SIP server drops the connection during a call; ACK
 * and BYE must then use the new connection and never the freed transport. */
#define main consumer_program_main
#include "../src/sip_consumer.c"
#undef main
#undef NDEBUG
#include <assert.h>
#include <netinet/in.h>
#include <sys/socket.h>

static char packet[8192];

static void pump(int milliseconds)
{
	pj_time_val delay = { 0, 10 };
	for (; milliseconds > 0; milliseconds -= 10)
		(void)pjsip_endpt_handle_events(app.endpoint, &delay);
}

static void expect(int peer, const char *method)
{
	ssize_t size;
	pump(200);
	size = recv(peer, packet, sizeof(packet) - 1, MSG_DONTWAIT);
	assert(size > 0);
	packet[size] = 0;
	assert(strncmp(packet, method, strlen(method)) == 0);
}

static void registered(pjsip_transport *transport)
{
	struct pjsip_regc_cbparam param = { 0 };
	pjsip_rx_data response = { 0 };
	response.tp_info.transport = transport;
	param.code = 200;
	param.expiration = 300;
	param.rdata = &response;
	outbound_regc_cb(&param);
}

static pj_bool_t answer(pjsip_rx_data *response)
{
	if (response->msg_info.cseq->method.id == PJSIP_INVITE_METHOD)
		assert(send_outbound_ack(app.outbound_invite, response) == PJ_SUCCESS);
	return PJ_TRUE;
}

static pjsip_module answer_module = {
	.name = { (char *)"answer", 6 }, .id = -1,
	.priority = PJSIP_MOD_PRIORITY_APPLICATION, .on_rx_response = answer,
};

int main(void)
{
	struct sockaddr_in address = { .sin_family = AF_INET };
	socklen_t length = sizeof(address);
	pj_caching_pool pool;
	pj_sockaddr_in local;
	pj_str_t loopback = pj_str("127.0.0.1");
	pjsip_method options;
	pjsip_tx_data *request;
	pjsip_transport *first;
	char uri[96], reply[2048];
	pj_str_t target;
	int listener = socket(AF_INET, SOCK_STREAM, 0), peer;

	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
	assert(listen(listener, 2) == 0);
	assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
	snprintf(uri, sizeof(uri), "sip:pbx@127.0.0.1:%u;transport=tcp", ntohs(address.sin_port));
	target = pj_str(uri);

	pj_log_set_level(0);
	assert(pj_init() == PJ_SUCCESS && pjlib_util_init() == PJ_SUCCESS);
	/* Zero capacity returns freed pools to malloc, so ASan sees stale use. */
	pj_caching_pool_init(&pool, NULL, 0);
	assert(pjsip_endpt_create(&pool.factory, NULL, &app.endpoint) == PJ_SUCCESS);
	assert(pjsip_tsx_layer_init_module(app.endpoint) == PJ_SUCCESS);
	assert(pjsip_endpt_register_module(app.endpoint, &answer_module) == PJ_SUCCESS);
	assert(pj_sockaddr_in_init(&local, &loopback, 0) == PJ_SUCCESS);
	assert(pjsip_tcp_transport_start(app.endpoint, &local, 1, NULL) == PJ_SUCCESS);
	assert(uloop_init() == 0);
	app.outbound = 1;

	assert(pjsip_endpt_create_request(app.endpoint, &pjsip_invite_method, &target,
		&target, &target, &target, NULL, 1, NULL, &request) == PJ_SUCCESS);
	remember_outbound_invite(request);
	assert(pjsip_endpt_send_request(app.endpoint, request, 30000, NULL, NULL) == PJ_SUCCESS);
	peer = accept(listener, NULL, NULL);
	expect(peer, "INVITE ");
	first = app.outbound_invite->tp_info.transport;
	registered(first);
	{
		char *via = strstr(packet, "Via:"), *end = strstr(packet, "Contact:");
		assert(via && end);
		/* Copy Via, From, To, Call-ID and CSeq; put the tag on the Contact line's To. */
		snprintf(reply, sizeof(reply), "SIP/2.0 200 OK\r\n");
		for (char *line = strtok(via, "\r\n"); line; line = strtok(NULL, "\r\n"))
			if (!strncmp(line, "Via:", 4) || !strncmp(line, "From:", 5) ||
			    !strncmp(line, "To:", 3) || !strncmp(line, "Call-ID:", 8) ||
			    !strncmp(line, "CSeq:", 5))
				snprintf(reply + strlen(reply), sizeof(reply) - strlen(reply),
					"%s%s\r\n", line, strncmp(line, "To:", 3) ? "" : ";tag=peer");
		snprintf(reply + strlen(reply), sizeof(reply) - strlen(reply),
			"Contact: <%s>\r\nContent-Length: 0\r\n\r\n", uri);
	}
	assert(send(peer, reply, strlen(reply), 0) > 0);
	pump(200);
	app.call.active = app.call.established = 1;
	strcpy(app.call.remote_tag, "peer");
	strcpy(app.dialog_contact, uri);

	/* Drop the first connection and register again over a second one. */
	close(peer);
	pump(300);
	pjsip_method_init_np(&options, &(pj_str_t){ (char *)"OPTIONS", 7 });
	assert(pjsip_endpt_create_request(app.endpoint, &options, &target, &target,
		&target, &target, NULL, 1, NULL, &request) == PJ_SUCCESS);
	pjsip_tx_data_add_ref(request);
	assert(pjsip_endpt_send_request_stateless(app.endpoint, request, NULL, NULL) == PJ_SUCCESS);
	peer = accept(listener, NULL, NULL);
	expect(peer, "OPTIONS ");
	registered(request->tp_info.transport);
	pjsip_tx_data_dec_ref(request);
	pump(200);

	assert(send(peer, reply, strlen(reply), 0) > 0);
	expect(peer, "ACK ");
	send_dialog_bye();
	expect(peer, "BYE ");

	/* With the flow down, BYE falls back to normal routing. */
	close(peer);
	pump(300);
	send_dialog_bye();
	peer = accept(listener, NULL, NULL);
	expect(peer, "BYE ");

	remember_outbound_invite(NULL);
	uloop_timeout_cancel(&app.outbound_register_retry);
	uloop_done();
	pjsip_endpt_destroy(app.endpoint);
	pj_caching_pool_destroy(&pool);
	pj_shutdown();
	puts("PASS: ACK and BYE survive a dropped SIP connection");
	return 0;
}
