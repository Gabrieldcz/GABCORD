package com.gabcord.test;

import com.gabcord.core.*;
import java.util.Map;

/** Teste rápido contra o servidor de produção: TLS + pin + VLX1 + hello com token falso (deve recusar com auth_result). */
public class ProdSmoke {
    public static void main(String[] a) throws Exception {
        long t0 = System.currentTimeMillis();
        SecureLink l = SecureLink.connect("144.33.12.173", 47890, "cedb7a8bb335abac4704ec46e43bb768e146c0d4930b20c0f380ec3c47afddad", 8000);
        System.out.println("TLS ok com pin em " + (System.currentTimeMillis() - t0) + " ms");
        l.send(Json.o("type", "hello", "app_version", "1.7.0-android", "platform", "android", "session_token", "",
                "supabase_access_token", "eyJfalso", "protocol_version", 1));
        l.setReadTimeout(20000);
        Map<String, Object> m = l.read();
        System.out.println("resposta: " + Json.write(m));
        l.close();
        // pin errado precisa falhar
        try {
            SecureLink.connect("144.33.12.173", 47890, "00" + "cedb7a8bb335abac4704ec46e43bb768e146c0d4930b20c0f380ec3c47afdd", 8000);
            System.out.println("FALHA: pin errado foi aceito");
        } catch (Exception e) {
            System.out.println("pin errado recusado: " + e.getMessage());
        }
    }
}
