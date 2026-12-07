-- 1. Ticket Pricing
INSERT INTO public.ticket_pricing (ticket_type, ticket_name, price, days_description, status)
VALUES
  ('weekday', 'Tiket Weekdays', 35000, 'Selasa–Jumat', 'active'),
  ('weekend', 'Tiket Weekend', 50000, 'Sabtu–Minggu', 'active')
ON CONFLICT (ticket_type) DO UPDATE
  SET ticket_name = EXCLUDED.ticket_name,
      price = EXCLUDED.price,
      days_description = EXCLUDED.days_description,
      status = EXCLUDED.status;

-- 2. Facilities
INSERT INTO public.facilities (facility_name, description, icon, display_order, status)
VALUES
  ('Kolam Ombak', 'Rasakan suasana bermain air dengan ombak buatan.', 'lucide:waves', 1, 'active'),
  ('Area Bajak Laut', 'Area bermain air bertema bajak laut untuk keluarga.', 'lucide:ship', 2, 'active'),
  ('Kolam Arus', 'Santai menyusuri kolam arus dan menikmati suasana waterpark.', 'lucide:dam', 3, 'active'),
  ('Wahana Seluncur', 'Pilihan seluncuran air untuk menambah keseruan bermain.', 'lucide:waves-ladder', 4, 'active')
ON CONFLICT (display_order) DO UPDATE
  SET facility_name = EXCLUDED.facility_name,
      description = EXCLUDED.description,
      icon = EXCLUDED.icon,
      status = EXCLUDED.status;

-- 3. Promotions
INSERT INTO public.promotions (promo_code, discount_type, discount_amount, start_date, end_date, status)
VALUES ('CITRALAND10', 'percentage', 10, CURRENT_DATE, CURRENT_DATE + 30, 'active')
ON CONFLICT (promo_code) DO NOTHING;

-- 4. Gallery Images (CTE digabung agar sintaks valid dan tetap idempoten)
WITH images(image_url, caption, display_order) AS (
  VALUES
    ('/images/waterpark-hero.webp', 'Citraland Waterpark Denpasar', 1),
    ('/images/gallery-pirate-pool.webp', 'Kolam bermain bertema bajak laut', 2),
    ('/images/gallery-water-slide.webp', 'Area seluncuran air anak', 3),
    ('/images/gallery-entrance.webp', 'Pintu masuk Citraland Waterpark', 4),
    ('/images/gallery-pirate-statue.webp', 'Dekorasi bajak laut di area waterpark', 5)
),
updated AS (
  UPDATE public.gallery_images AS existing
  SET image_url = images.image_url,
      caption = images.caption,
      display_order = images.display_order,
      status = 'published'
  FROM images
  WHERE existing.image_url = images.image_url
     OR existing.caption = images.caption
  RETURNING existing.image_url
)
INSERT INTO public.gallery_images (image_url, caption, display_order, status)
SELECT images.image_url, images.caption, images.display_order, 'published'
FROM images
WHERE NOT EXISTS (
  SELECT 1 FROM public.gallery_images AS existing
  WHERE existing.image_url = images.image_url
);

-- 5. Admin Users
-- change the values to your desired admin email, full name, phone, and role. after done runing the migrations change back to the default values
INSERT INTO public.admin_users (email, full_name, phone, role)
VALUES ('admin123@gmail.com', 'admin123', '081234567890', 'super_admin')
ON CONFLICT (email) DO UPDATE
  SET full_name = EXCLUDED.full_name,
      phone = EXCLUDED.phone,
      role = EXCLUDED.role;

-- 6. Gates (ESP32)
-- INI BUAT TES DOANG NANTI GANTI JADI RANDOM HEX
INSERT INTO public.gates (gate_name, api_key_hash, is_active)
VALUES ('Gate Utama', encode(extensions.digest('letmein', 'sha256'), 'hex'), true)
ON CONFLICT (api_key_hash) DO UPDATE
  SET gate_name = EXCLUDED.gate_name,
      is_active = EXCLUDED.is_active;
